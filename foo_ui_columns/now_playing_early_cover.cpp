#include "pch.h"

#include "now_playing_early_cover.h"

#include "menu_items.h"
#include "nocturne_layered.h"
#include "nocturne_surface.h"
#include "now_playing_cover_zoom.h"
#include "now_playing_style_transition.h"
#include "splitter.h"

// 說明見 now_playing_early_cover.h

namespace cui::early_cover {

namespace {

constexpr wchar_t window_class_name[] = L"NocturneEarlyCover";

// main.xml（fb2k-modern）的尺寸，單位 DIP（同 nocturne_static_page.cpp）：播放列上緣 12 是進度條，
// 下面那一排離左緣 16 放 72×72、圓角 4 的小封面，上下置中；展開頁的大封面圓角 8
constexpr float bar_row_top = 12.f;
constexpr float small_left = 16.f;
constexpr float small_cover = 72.f;
constexpr float small_radius = 4.f;
constexpr float big_radius = 8.f;
// 讀封面時縮成這個大小（DIP，同靜態頁：大封面最大約 660）
constexpr float cover_load_size = 680.f;

// fb2k 通知到了以後再蓋多久（ESLyric 換封面會自己溶約 0.26 秒，加上讀圖），然後淡出多久
constexpr ULONGLONG keep_after_new_track_ms = 450;
constexpr ULONGLONG fade_ms = 150;
constexpr UINT fade_frame_ms = 15;

float dip_scale()
{
    return static_cast<float>(uih::scale_dpi_value(1000)) / 1000.f;
}

struct Popup {
    HWND wnd{};
    RECT rect{};
    // 圖在這個視窗裡的位置和大小（視窗座標）；封面比欄寬時圖比視窗寬、往左超出（2026-12-14），其他時候同整個視窗
    RECT image{};
    float radius{};
    nocturne_layered::Buffer buffer;
    bool painted{};
};

// 封面：背景執行緒讀、縮成方形
metadb_handle_ptr g_track;
std::shared_ptr<Gdiplus::Bitmap> g_cover;
bool g_cover_loaded{};
uint64_t g_generation{};

bool g_showing{};
Popup g_small;
Popup g_big;
HWND g_owner{};

// 淡出：0＝沒在淡出；開始淡出前要等到的時間、開始淡出的時間
ULONGLONG g_fade_after{};
ULONGLONG g_fade_start{};
UINT_PTR g_timer{};

void destroy(Popup& popup)
{
    if (popup.wnd)
        DestroyWindow(popup.wnd);
    popup.wnd = nullptr;
    popup.rect = {};
    popup.image = {};
    popup.buffer.reset();
    popup.painted = false;
}

void stop_timer()
{
    if (g_timer)
        KillTimer(nullptr, g_timer);
    g_timer = 0;
}

void hide_all()
{
    stop_timer();
    g_showing = false;
    g_fade_after = 0;
    g_fade_start = 0;
    destroy(g_small);
    destroy(g_big);
    g_owner = nullptr;
}

bool register_class()
{
    static const auto registered = [] {
        WNDCLASSEX window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = DefWindowProc;
        window_class.hInstance = core_api::get_my_instance();
        window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
        window_class.lpszClassName = window_class_name;
        return RegisterClassEx(&window_class) != 0;
    }();
    return registered;
}

// 畫好整張（封面切成圓角、邊緣反鋸齒）貼上去；封面還沒讀好就先不顯示
void paint(Popup& popup, BYTE alpha)
{
    if (!popup.wnd || !g_cover_loaded)
        return;
    const auto width = static_cast<int>(popup.rect.right - popup.rect.left);
    const auto height = static_cast<int>(popup.rect.bottom - popup.rect.top);
    if (width <= 0 || height <= 0 || !popup.buffer.ensure(width, height))
        return;

    nocturne_layered::paint(popup.buffer, [&](Gdiplus::Graphics& g) {
        const Gdiplus::RectF box(0.f, 0.f, static_cast<float>(width), static_cast<float>(height));
        Gdiplus::GraphicsPath path;
        nocturne_surface::add_rounded(path, box, popup.radius);
        if (!g_cover) {
            const Gdiplus::SolidBrush placeholder(Gdiplus::Color(255, 48, 48, 48));
            g.FillPath(&placeholder, &path);
            return;
        }
        // 先縮到圖的大小（完整正方形），再用材質筆刷填這一格的圓角路徑：邊緣才有反鋸齒（SetClip 的邊是鋸齒）。
        // 封面比欄寬時這一格只是欄裡那一段，材質往左平移，露出的跟 ESLyric 一樣（圖不縮放、只切兩邊）
        const auto image_width = static_cast<int>(popup.image.right - popup.image.left);
        const auto image_height = static_cast<int>(popup.image.bottom - popup.image.top);
        if (image_width <= 0 || image_height <= 0)
            return;
        Gdiplus::Bitmap scaled(image_width, image_height, PixelFormat32bppPARGB);
        {
            Gdiplus::Graphics sg(&scaled);
            sg.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
            sg.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
            sg.DrawImage(g_cover.get(),
                Gdiplus::RectF(0.f, 0.f, static_cast<float>(image_width), static_cast<float>(image_height)));
        }
        Gdiplus::TextureBrush brush(&scaled);
        brush.TranslateTransform(static_cast<float>(popup.image.left), static_cast<float>(popup.image.top));
        g.FillPath(&brush, &path);
    });

    POINT origin{popup.rect.left, popup.rect.top};
    const auto screen_dc = wil::GetDC(nullptr);
    popup.buffer.present(popup.wnd, screen_dc.get(), &origin, alpha);
    popup.painted = true;
}

// 一格：視窗放在哪（螢幕座標）、圖照哪個方框畫（螢幕座標，沒給就是整個視窗）
struct Placement {
    RECT window{};
    RECT image{};
};

// 放到 placement；沒有就拿掉。大小或圖的位置變了要重畫
void place(Popup& popup, const std::optional<Placement>& placement, float radius, HWND owner)
{
    if (!placement || placement->window.right <= placement->window.left
        || placement->window.bottom <= placement->window.top) {
        destroy(popup);
        return;
    }
    const auto* rect = &placement->window;
    if (popup.wnd && GetWindow(popup.wnd, GW_OWNER) != owner)
        destroy(popup);

    auto image = placement->image;
    OffsetRect(&image, -rect->left, -rect->top);
    const auto resized = !popup.wnd || popup.rect.right - popup.rect.left != rect->right - rect->left
        || popup.rect.bottom - popup.rect.top != rect->bottom - rect->top || !EqualRect(&popup.image, &image);
    const auto moved = !EqualRect(&popup.rect, rect);

    if (!popup.wnd) {
        if (!register_class())
            return;
        popup.wnd = CreateWindowEx(WS_EX_LAYERED | WS_EX_TRANSPARENT | WS_EX_TOOLWINDOW | WS_EX_NOACTIVATE,
            window_class_name, L"", WS_POPUP, rect->left, rect->top, rect->right - rect->left,
            rect->bottom - rect->top, owner, nullptr, core_api::get_my_instance(), nullptr);
        if (!popup.wnd)
            return;
        BOOL disable_transitions = TRUE;
        DwmSetWindowAttribute(popup.wnd, DWMWA_TRANSITIONS_FORCEDISABLED, &disable_transitions, sizeof(disable_transitions));
    }
    popup.rect = *rect;
    popup.image = image;
    popup.radius = radius;

    if (resized || !popup.painted)
        paint(popup, 255);
    else if (moved)
        SetWindowPos(popup.wnd, nullptr, rect->left, rect->top, 0, 0, SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);

    if (popup.painted && !IsWindowVisible(popup.wnd)) {
        // 換歌轉場的截圖還蓋著展開頁時放在它底下，跟著整頁一起淡進來；沒有就放在主視窗的最上層
        const auto covering = style_transition::covering_window();
        SetWindowPos(popup.wnd, covering ? covering : HWND_TOP, 0, 0, 0, 0,
            SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    }
}

std::optional<Placement> small_rect(const RECT& bar)
{
    const auto s = dip_scale();
    const auto row_top = static_cast<float>(bar.top) + bar_row_top * s;
    const auto row_mid = (row_top + static_cast<float>(bar.bottom)) / 2.f;
    const auto side = small_cover * s;
    const auto left = static_cast<float>(bar.left) + small_left * s;
    const auto top = row_mid - side / 2.f;
    const RECT rect{std::lround(left), std::lround(top), std::lround(left + side), std::lround(top + side)};
    return Placement{rect, rect};
}

std::optional<Placement> big_rect(const RECT& stage)
{
    // 資訊卡模式沒有封面
    if (main_menu::get_now_playing_style() == 3)
        return {};
    const auto width = static_cast<int>(stage.right - stage.left);
    const auto height = static_cast<int>(stage.bottom - stage.top);
    const auto solo = main_menu::get_now_playing_mode() == main_menu::NowPlayingMode::cover;
    auto rect = solo ? cover_zoom::solo_cover_rect_in_stage(width, height) : cover_zoom::cover_rect_in_stage(width, height);
    if (!rect)
        return {};
    // 視窗只開看得到的那一塊（封面比欄寬時是欄裡那一段，2026-12-14），圖照完整正方形
    auto visible = solo ? rect : cover_zoom::cover_visible_rect_in_stage(width, height);
    if (!visible)
        return {};
    OffsetRect(&*rect, stage.left, stage.top);
    OffsetRect(&*visible, stage.left, stage.top);
    return Placement{*visible, *rect};
}

void layout()
{
    if (!g_showing)
        return;

    RECT bar{};
    HWND owner{};
    if (!panels::splitter::FlatSplitterPanel::s_get_now_playing_bar(bar, owner) || !IsWindowVisible(owner)
        || IsIconic(owner)) {
        destroy(g_small);
        destroy(g_big);
        return;
    }
    g_owner = owner;
    const auto s = dip_scale();
    place(g_small, small_rect(bar), small_radius * s, owner);

    RECT stage{};
    HWND stage_owner{};
    std::optional<Placement> big;
    if (panels::splitter::FlatSplitterPanel::s_get_now_playing_stage(stage, stage_owner) && stage_owner == owner)
        big = big_rect(stage);
    place(g_big, big, big_radius * s, owner);
}

void CALLBACK on_timer(HWND, UINT, UINT_PTR, DWORD)
{
    const auto now = GetTickCount64();
    if (!g_fade_after) {
        stop_timer();
        return;
    }
    if (now < g_fade_after)
        return;
    if (!g_fade_start)
        g_fade_start = now;
    const auto progress = std::min(1.0, static_cast<double>(now - g_fade_start) / static_cast<double>(fade_ms));
    if (progress >= 1.0) {
        hide_all();
        return;
    }
    const auto alpha = static_cast<BYTE>(std::lround(255.0 * (1.0 - progress)));
    const auto screen_dc = wil::GetDC(nullptr);
    for (auto* popup : {&g_small, &g_big}) {
        if (popup->wnd && popup->painted)
            popup->buffer.present(popup->wnd, screen_dc.get(), nullptr, alpha);
    }
}

void start_load(const metadb_handle_ptr& track)
{
    const auto generation = ++g_generation;
    g_track = track;
    g_cover.reset();
    g_cover_loaded = false;
    const auto size_px = static_cast<int>(std::lround(cover_load_size * dip_scale()));

    // 跟靜態頁、下一首卡片同一套：正面封面取中間的正方形；沒有就用 fb2k 的「沒封面佔位圖」
    std::thread([track, size_px, generation] {
        std::shared_ptr<Gdiplus::Bitmap> result;

        const auto load_front = [size_px](const album_art_extractor_instance_v2::ptr& instance,
                                    abort_callback& abort) -> std::shared_ptr<Gdiplus::Bitmap> {
            try {
                album_art_data_ptr data;
                if (!instance->query(album_art_ids::cover_front, data, abort) || !data.is_valid() || data->get_size() == 0)
                    return nullptr;

                wil::com_ptr<IStream> stream;
                stream.attach(
                    SHCreateMemStream(static_cast<const BYTE*>(data->get_ptr()), gsl::narrow<UINT>(data->get_size())));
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
        if (!result) {
            try {
                result = load_front(album_art_manager_v2::get()->open_stub(abort), abort);
            } catch (...) {
            }
        }

        fb2k::inMainThread([result, generation] {
            if (generation != g_generation)
                return;
            g_cover = result;
            g_cover_loaded = true;
            // 已經在蓋了（封面晚到）：現在才畫得出來
            if (g_showing && !g_fade_after) {
                g_small.painted = g_big.painted = false;
                layout();
            }
        });
    }).detach();
}

} // namespace

void prefetch(const metadb_handle_ptr& track)
{
    if (track.is_valid() && track != g_track)
        start_load(track);
}

void show(const metadb_handle_ptr& track)
{
    hide_all();
    prefetch(track);
    g_showing = true;
    layout();
}

void follow()
{
    if (g_showing && !g_fade_after)
        layout();
}

void on_new_track(bool matched)
{
    if (!g_showing)
        return;
    if (!matched) {
        hide_all();
        return;
    }
    g_fade_after = GetTickCount64() + keep_after_new_track_ms;
    g_fade_start = 0;
    if (!g_timer)
        g_timer = SetTimer(nullptr, 0, fade_frame_ms, on_timer);
}

void hide()
{
    hide_all();
}

} // namespace cui::early_cover
