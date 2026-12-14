#include "pch.h"

#include "nocturne_static_page.h"

#include "expanded_cover_bg.h"
#include "menu_items.h"
#include "next_track_toast.h"
#include "nocturne_surface.h"
#include "now_playing_cover_zoom.h"
#include "splitter.h"
#include "volume_chip.h"

// 說明見 nocturne_static_page.h

namespace cui::nocturne_static_page {

namespace {

constexpr wchar_t window_class_name[] = L"NocturneStaticPage";

// ===== main.xml（fb2k-modern）的尺寸，單位 DIP =====
// 播放列：高 138，上緣 12 是進度條（row 的 margin-top），底色 rgb(24,24,24)
constexpr float bar_height = 138.f;
constexpr float bar_row_top = 12.f;
constexpr BYTE bar_grey = 24;
// 左欄：離左緣 16、小封面 72（圓角 4）、再隔 16 是兩行字；欄寬是（播放列寬 − 中間 310）÷ 2 的 80%
constexpr float info_left = 16.f;
constexpr float small_cover = 72.f;
constexpr float small_cover_radius = 4.f;
constexpr float info_gap = 16.f;
constexpr float mid_width = 310.f;
// 兩行字：歌名 20（框高 27、上 -2、下 -4）、第二行 15（框高 24、上 1），整組上下置中
constexpr float bar_title_size = 20.f;
constexpr float bar_title_box = 27.f;
constexpr float bar_sub_size = 15.f;
constexpr float bar_sub_box = 24.f;
// 控制鈕：圖示 16，中心離播放鍵中心 隨機 -123、上一首 -65、下一首 +65、循環 +123；播放鍵白圓 56、圖示 20（往右 3、往下 1）
constexpr float icon_size = 16.f;
constexpr float play_disc = 56.f;
constexpr float play_icon_size = 20.f;
// 右邊：停止鈕 64 格、圖示 20；圖示模式時右邊那串是 停止 64＋靜音 4＋64＋右留白 12，
// 不是圖示模式時靜音後面還有音量條 140、dB 148（音量條和 dB 不畫，只畫停止與靜音圖示）
constexpr float side_button = 64.f;
constexpr float side_right_pad = 12.f;
constexpr float mute_margin = 4.f;
constexpr float volume_bar_and_db = 140.f + 148.f;
// 展開頁「純封面」（stage-solo）：封面 620（圓角 8、有陰影）、歌名 40（上 24、框高 54、下 -11）、藝人 · 年份 22（上 10、框高 30），
// 整組在展開頁裡上下置中；字框寬是展開頁的 60%
constexpr float solo_cover = 620.f;
constexpr float solo_cover_radius = 8.f;
constexpr float solo_title_size = 40.f;
constexpr float solo_title_gap = 24.f;
constexpr float solo_title_box = 54.f;
constexpr float solo_title_after = -11.f;
constexpr float solo_sub_size = 22.f;
constexpr float solo_sub_gap = 10.f;
constexpr float solo_sub_box = 30.f;
constexpr float solo_text_width = 0.6f;
// 封面放不下時，上下至少留這麼多
constexpr float solo_min_margin = 24.f;
// 封面在左的模式（歌詞、VU、頻譜和兩種組合，main.xml 的 cover-big）：圓角、陰影跟純封面一樣；
// 歌名與「藝人 · 專輯 · 年份」放在歌詞欄，字級照純封面，整組對齊封面的垂直中心（2026-12-10）。
// 標記裡沒有歌詞欄時，從展開頁寬的這個比例開始、右邊留這個比例
constexpr float column_fallback_left = 0.55f;
constexpr float column_fallback_right = 0.05f;
// 讀封面時縮成這個大小（DIP）：純封面 620、封面在左 600、精簡 660，取最大的再多一點，放大時不糊
constexpr float cover_load_size = 680.f;

// 拿掉時淡出：每一格的間隔（實際由 GetTickCount64 算進度）
constexpr UINT_PTR fade_timer_id = 1;
constexpr UINT fade_frame_ms = 15;

// 文字顏色（main.xml）：主要 241、次要 200（展開頁）／170（播放列）；圖示 241 的 86%，關著的 45%
constexpr BYTE text_bright = 241;
constexpr BYTE text_solo_sub = 200;
constexpr BYTE text_bar_sub = 170;
constexpr BYTE icon_alpha_on = 219;
constexpr BYTE icon_alpha_off = 115;

// 字型：照版面檔 <props id="txt"> 的字型（2026-12-14，cover_zoom::layout_text()）；版面檔沒寫時用 219 的華康硬筆。
// 圖示用 Segoe MDL2
constexpr wchar_t text_face[] = L"DFHanziPen-W5";
constexpr wchar_t icon_face[] = L"Segoe MDL2 Assets";

// 圖示字元（main.xml 同一組）
constexpr wchar_t glyph_shuffle[] = L"";
constexpr wchar_t glyph_previous[] = L"";
constexpr wchar_t glyph_pause[] = L"";
constexpr wchar_t glyph_play[] = L"";
constexpr wchar_t glyph_next[] = L"";
constexpr wchar_t glyph_repeat_track[] = L"";
constexpr wchar_t glyph_repeat_playlist[] = L"";
constexpr wchar_t glyph_stop[] = L"";
constexpr wchar_t glyph_volume[] = L"";

// 每一頁畫好的圖（跟視窗一樣大）
std::unordered_map<HWND, wil::unique_hbitmap> g_bitmaps;
// 正在淡出的頁面：開始時間、長度（ms）
std::unordered_map<HWND, std::pair<ULONGLONG, UINT>> g_fades;

// 封面：背景執行緒讀、縮成方形；換歌才重讀
metadb_handle_ptr g_cover_track;
std::shared_ptr<Gdiplus::Bitmap> g_cover;
uint64_t g_cover_generation{};
bool g_waiting_fonts{};

float dip_scale()
{
    return static_cast<float>(uih::scale_dpi_value(1000)) / 1000.f;
}

std::wstring format_track(const metadb_handle_ptr& track, const char* script)
{
    service_ptr_t<titleformat_object> object;
    titleformat_compiler::get()->compile_safe(object, script);
    pfc::string8 text;
    track->format_title(nullptr, text, object, nullptr);
    return pfc::stringcvt::string_wide_from_utf8(text.c_str()).get_ptr();
}

// 這一刻要畫的內容
struct Content {
    bool has_track{};
    std::wstring title;
    std::wstring solo_sub;   // 藝人 · 年份（展開頁）
    std::wstring bar_sub;    // 藝人 · 專輯 · 年份（播放列）
    std::wstring background; // 封面虛化背景圖的路徑；沒有就是純深色
    bool playing{};          // 播放中而且沒暫停：中間畫暫停圖示
    bool shuffle{};
    int repeat{};            // 0 關、1 清單循環、2 單曲循環
};

void read_playback_order(Content& content)
{
    const auto api = playlist_manager::get();
    const auto index = api->playback_order_get_active();
    const std::string_view name = api->playback_order_get_name(index);
    content.shuffle = name.find("Shuffle") != std::string_view::npos || index == 4;
    if (name.find("Repeat (track)") != std::string_view::npos || index == 2)
        content.repeat = 2;
    else if (name.find("Repeat (playlist)") != std::string_view::npos || index == 1)
        content.repeat = 1;
}

void start_cover_load(const metadb_handle_ptr& track, int size_px);
void render_all();

Content gather()
{
    Content content;
    read_playback_order(content);

    const auto control = playback_control::get();
    content.playing = control->is_playing() && !control->is_paused();

    metadb_handle_ptr track;
    if (!control->get_now_playing(track) || !track.is_valid()) {
        g_cover_track.release();
        g_cover.reset();
        ++g_cover_generation;
        return content;
    }

    content.has_track = true;
    content.title = format_track(track, "%title%");
    content.solo_sub = format_track(track, "[%artist%][$ifgreater($len(%date%),0, · $left(%date%,4),)]");
    content.bar_sub = format_track(
        track, "[%artist%][$ifgreater($len(%album%),0, · %album%,)][$ifgreater($len(%date%),0, · $left(%date%,4),)]");

    try {
        if (const auto path = expanded_cover_bg::background_path_for(track); path && !path->empty())
            content.background = pfc::stringcvt::string_wide_from_utf8(path->c_str()).get_ptr();
    } catch (...) {
    }

    if (g_cover_track != track) {
        g_cover_track = track;
        start_cover_load(track, static_cast<int>(std::lround(cover_load_size * dip_scale())));
    }

    return content;
}

// 展開頁那一塊照進入暫停前的模式排（2026-12-10 使用者要求：切回來時封面不能從中間跳到左邊）：
// 大封面的位置跟放大圖片按鈕用同一組函式（照 main.xml 的 nocturne-cover-zoom 標記算），跟 ESLyric 畫的對齊
struct StageLayout {
    bool valid{};
    bool solo{};                          // 純封面：歌名在封面下面置中；其他模式：歌名在歌詞欄
    Gdiplus::RectF stage;                 // 展開頁在這一頁裡的位置
    Gdiplus::RectF cover;                 // 大封面（完整正方形：圖的位置和大小）
    Gdiplus::RectF visible;               // 大封面看得到的那一塊（封面比欄寬時是封面跟欄的交集，其他時候同 cover）
    std::optional<Gdiplus::RectF> column; // 歌詞欄（整個展開頁高）
};

// 展開頁沒有完全展開（收合、動畫中）或標記算不出封面時傳回 valid＝false，改照原本的純封面排法
StageLayout stage_layout(HWND page)
{
    StageLayout layout;
    RECT stage{};
    HWND owner{};
    if (!panels::splitter::FlatSplitterPanel::s_get_now_playing_stage(stage, owner))
        return layout;
    MapWindowPoints(HWND_DESKTOP, page, reinterpret_cast<POINT*>(&stage), 2);
    const auto stage_width = static_cast<int>(stage.right - stage.left);
    const auto stage_height = static_cast<int>(stage.bottom - stage.top);

    layout.solo = main_menu::get_now_playing_mode() == main_menu::NowPlayingMode::cover;
    const auto cover = layout.solo ? cover_zoom::solo_cover_rect_in_stage(stage_width, stage_height)
                                   : cover_zoom::cover_rect_in_stage(stage_width, stage_height);
    if (!cover)
        return layout;

    const auto to_page = [&stage](const RECT& rect) {
        return Gdiplus::RectF(static_cast<float>(stage.left + rect.left), static_cast<float>(stage.top + rect.top),
            static_cast<float>(rect.right - rect.left), static_cast<float>(rect.bottom - rect.top));
    };
    layout.stage = Gdiplus::RectF(static_cast<float>(stage.left), static_cast<float>(stage.top),
        static_cast<float>(stage_width), static_cast<float>(stage_height));
    layout.cover = to_page(*cover);
    layout.visible = layout.cover;
    if (!layout.solo) {
        // 封面比欄寬時（169 系列 16:9）ESLyric 只露出欄裡那一段（2026-12-14 Step 1 實測：內容不縮放只切兩邊、
        // 裁過的四角都是圓角、陰影沿著這一塊畫），這裡照同樣的樣子畫
        if (const auto visible = cover_zoom::cover_visible_rect_in_stage(stage_width, stage_height))
            layout.visible = to_page(*visible);
        if (const auto column = cover_zoom::lyrics_column_in_stage(stage_width, stage_height))
            layout.column = to_page(*column);
    }
    layout.valid = true;
    return layout;
}

void add_rounded(Gdiplus::GraphicsPath& path, const Gdiplus::RectF& rect, float radius)
{
    nocturne_surface::add_rounded(path, rect, radius);
}

// 圖照 image（完整正方形）的位置和大小畫，只露出 clip 那一塊（圓角）；clip 跟 image 一樣時就是整張
void draw_cover(Gdiplus::Graphics& g, const Gdiplus::RectF& image, const Gdiplus::RectF& clip, float radius, Gdiplus::Bitmap* cover)
{
    Gdiplus::GraphicsPath path;
    add_rounded(path, clip, radius);
    if (cover) {
        g.SetClip(&path);
        g.DrawImage(cover, image);
        g.ResetClip();
    } else {
        const Gdiplus::SolidBrush placeholder(Gdiplus::Color(255, 48, 48, 48));
        g.FillPath(&placeholder, &path);
    }
}

void draw_cover(Gdiplus::Graphics& g, const Gdiplus::RectF& box, float radius, Gdiplus::Bitmap* cover)
{
    draw_cover(g, box, box, radius, cover);
}

// 一行字的字級、字框上緣（相對各自的基準：純封面是大封面下緣、播放列是那排中線）、框高，單位 DIP。
// 標記有寫（2026-12-14，cover_zoom::layout_text()）時照標記，而且字框不留 GDI+ 預設的左右空白（tight），
// 這樣靠左的字起點才跟 ESLyric 一樣（Step 1 實測播放列的字起點多 4～5 px）；沒寫照 DLL 原本的值，畫面不變
struct TextLine {
    float size{};
    float top{};
    float box{};
    bool tight{};
};

TextLine resolve_line(const cover_zoom::TextMetric& metric, float size, float top, float box)
{
    if (!metric.size && !metric.top)
        return {size, top, box, false};
    const auto marked_size = metric.size.value_or(size);
    // 字框只用來裁切（靠上排、不換行），放寬到字級的兩倍，換大字級或別的字型也不會切到
    return {marked_size, metric.top.value_or(top), std::max(box, marked_size * 2.f), true};
}

// tight：拿掉 GDI+ 預設在字串兩端各加的 1/6 em 空白（框往外擴同樣的量，字起點就落在框原本的左緣；
// 置中的字位置不變）。不改用 GenericTypographic，是因為它會連帶拿掉裁切和刪節號
void draw_text(Gdiplus::Graphics& g, const std::wstring& text, const Gdiplus::FontFamily& family, Gdiplus::FontStyle style,
    float size, Gdiplus::RectF box, BYTE grey, Gdiplus::StringAlignment align, bool tight = false)
{
    if (text.empty() || box.Width <= 0)
        return;
    const Gdiplus::Font font(&family, size, style, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format(Gdiplus::StringFormatFlagsNoWrap);
    format.SetAlignment(align);
    format.SetLineAlignment(Gdiplus::StringAlignmentNear);
    format.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    if (tight) {
        const auto padding = size / 6.f;
        box.X -= padding;
        box.Width += padding * 2.f;
    }
    const Gdiplus::SolidBrush brush(Gdiplus::Color(255, grey, grey, grey));
    g.DrawString(text.c_str(), -1, &font, box, &format, &brush);
}

// 圖示置中畫在 (cx, cy)
void draw_icon(Gdiplus::Graphics& g, const wchar_t* glyph, const Gdiplus::FontFamily& family, float size, float cx, float cy,
    const Gdiplus::Color& colour)
{
    const Gdiplus::Font font(&family, size, Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
    Gdiplus::StringFormat format(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
    format.SetAlignment(Gdiplus::StringAlignmentCenter);
    format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    const Gdiplus::SolidBrush brush(colour);
    g.DrawString(glyph, -1, &font, Gdiplus::RectF(cx - size * 2, cy - size * 2, size * 4, size * 4), &format, &brush);
}

// 封面虛化背景：照 ESLyric 面板背景的「填充」鋪滿（比例不變、多的切掉），放大用雙線性（面板也是）
void draw_background(Gdiplus::Graphics& g, const std::wstring& path, int width, int height)
{
    if (path.empty())
        return;
    Gdiplus::Bitmap image(path.c_str());
    const auto image_width = static_cast<float>(image.GetWidth());
    const auto image_height = static_cast<float>(image.GetHeight());
    if (image.GetLastStatus() != Gdiplus::Ok || image_width <= 0 || image_height <= 0)
        return;

    const auto scale = std::max(width / image_width, height / image_height);
    const auto draw_width = image_width * scale;
    const auto draw_height = image_height * scale;
    Gdiplus::ImageAttributes attributes;
    attributes.SetWrapMode(Gdiplus::WrapModeTileFlipXY);
    g.SetInterpolationMode(Gdiplus::InterpolationModeBilinear);
    g.DrawImage(&image,
        Gdiplus::RectF((width - draw_width) / 2.f, (height - draw_height) / 2.f, draw_width, draw_height), 0.f, 0.f,
        image_width, image_height, Gdiplus::UnitPixel, &attributes);
    g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
}

// 版面檔的字型（沒寫時用華康硬筆）；這台電腦沒裝就退回 Columns UI 的標籤字型
std::unique_ptr<Gdiplus::FontFamily> text_family(const std::wstring& layout_face)
{
    auto family = std::make_unique<Gdiplus::FontFamily>(layout_face.empty() ? text_face : layout_face.c_str());
    if (family->GetLastStatus() != Gdiplus::Ok)
        return nocturne_surface::theme_family();
    return family;
}

void draw_page(Gdiplus::Graphics& g, int width, int height, const Content& content, const StageLayout& layout)
{
    const auto s = dip_scale();
    const auto w = static_cast<float>(width);
    const auto h = static_cast<float>(height);
    const auto bar_top = h - bar_height * s;
    auto* cover = content.has_track ? g_cover.get() : nullptr;
    const auto layout_text = cover_zoom::layout_text();

    g.Clear(Gdiplus::Color(255, bar_grey, bar_grey, bar_grey));
    if (content.has_track)
        draw_background(g, content.background, width, height);

    // 字型表還沒暖機完：先不畫字（在主執行緒用名稱建字型會卡住整個介面），做完再重畫
    const auto fonts_ready = next_track_toast::gdiplus_fonts_ready();
    std::unique_ptr<Gdiplus::FontFamily> text;
    std::unique_ptr<Gdiplus::FontFamily> icons;
    if (fonts_ready) {
        text = text_family(layout_text.font_family);
        icons = std::make_unique<Gdiplus::FontFamily>(icon_face);
        if (icons->GetLastStatus() != Gdiplus::Ok)
            icons.reset();
    }
    const auto text_style = text ? nocturne_surface::regular_style(*text) : Gdiplus::FontStyleRegular;

    // ===== 展開頁那一塊：照進入暫停前的模式，大封面放在 ESLyric 畫的同一個位置 =====
    if (content.has_track && layout.valid) {
        const auto& box = layout.cover;
        // 陰影和圓角照看得到的那一塊，圖照完整正方形（純封面、沒比欄寬時兩個一樣）
        nocturne_surface::paint_shadow(g, layout.visible, solo_cover_radius * s, static_cast<int>(std::lround(14 * s)));
        draw_cover(g, box, layout.visible, solo_cover_radius * s, cover);

        if (text && layout.solo) {
            // 純封面：歌名與「藝人 · 年份」在封面下面置中（同下面的後備排法）；字級、離封面下緣多遠照標記，沒寫照原本的值
            const auto text_width = layout.stage.Width * solo_text_width;
            const auto text_left = layout.stage.X + (layout.stage.Width - text_width) / 2.f;
            const auto title = resolve_line(layout_text.solo_title, solo_title_size, solo_title_gap, solo_title_box);
            const auto sub = resolve_line(layout_text.solo_sub, solo_sub_size,
                solo_title_gap + solo_title_box + solo_title_after + solo_sub_gap, solo_sub_box);
            draw_text(g, content.title, *text, text_style, title.size * s,
                Gdiplus::RectF(text_left, box.GetBottom() + title.top * s, text_width, title.box * s), text_bright,
                Gdiplus::StringAlignmentCenter, title.tight);
            draw_text(g, content.solo_sub, *text, text_style, sub.size * s,
                Gdiplus::RectF(text_left, box.GetBottom() + sub.top * s, text_width, sub.box * s), text_solo_sub,
                Gdiplus::StringAlignmentCenter, sub.tight);
        } else if (text) {
            // 封面在左：歌名與「藝人 · 專輯 · 年份」放在歌詞欄、靠左，整組對齊封面的垂直中心。
            // 這裡 ESLyric 畫的是歌詞，沒有要對齊的字，字級維持原本的（只有字型跟著版面檔換）
            const auto column = layout.column.value_or(Gdiplus::RectF(layout.stage.X + layout.stage.Width * column_fallback_left,
                layout.stage.Y, layout.stage.Width * (1.f - column_fallback_left - column_fallback_right), layout.stage.Height));
            const auto block = (solo_title_box + solo_title_after + solo_sub_gap + solo_sub_box) * s;
            const auto title_top = box.Y + box.Height / 2.f - block / 2.f;
            draw_text(g, content.title, *text, text_style, solo_title_size * s,
                Gdiplus::RectF(column.X, title_top, column.Width, solo_title_box * s), text_bright,
                Gdiplus::StringAlignmentNear);
            const auto sub_top = title_top + (solo_title_box + solo_title_after + solo_sub_gap) * s;
            draw_text(g, content.bar_sub, *text, text_style, solo_sub_size * s,
                Gdiplus::RectF(column.X, sub_top, column.Width, solo_sub_box * s), text_solo_sub,
                Gdiplus::StringAlignmentNear);
        }
    } else if (content.has_track && bar_top > 0) {
        // 後備：照「純封面」的尺寸自己排（展開頁沒有完全展開，或版面檔沒有封面標記）
        const auto info_height = (solo_title_gap + solo_title_box + solo_title_after + solo_sub_gap + solo_sub_box) * s;
        const auto side = std::min(solo_cover * s, bar_top - info_height - solo_min_margin * s * 2);
        if (side > 0) {
            const auto top = (bar_top - side - info_height) / 2.f;
            const Gdiplus::RectF box((w - side) / 2.f, top, side, side);
            nocturne_surface::paint_shadow(g, box, solo_cover_radius * s, static_cast<int>(std::lround(14 * s)));
            draw_cover(g, box, solo_cover_radius * s, cover);

            if (text) {
                const auto text_width = w * solo_text_width;
                const auto title_top = box.GetBottom() + solo_title_gap * s;
                draw_text(g, content.title, *text, text_style, solo_title_size * s,
                    Gdiplus::RectF((w - text_width) / 2.f, title_top, text_width, solo_title_box * s), text_bright,
                    Gdiplus::StringAlignmentCenter);
                const auto sub_top = title_top + (solo_title_box + solo_title_after + solo_sub_gap) * s;
                draw_text(g, content.solo_sub, *text, text_style, solo_sub_size * s,
                    Gdiplus::RectF((w - text_width) / 2.f, sub_top, text_width, solo_sub_box * s), text_solo_sub,
                    Gdiplus::StringAlignmentCenter);
            }
        }
    }

    // ===== 播放列那一塊 =====
    const Gdiplus::SolidBrush bar_brush(Gdiplus::Color(255, bar_grey, bar_grey, bar_grey));
    g.FillRectangle(&bar_brush, Gdiplus::RectF(0, bar_top, w, h - bar_top));

    const auto row_top = bar_top + bar_row_top * s;
    const auto row_mid = (row_top + h) / 2.f;

    if (content.has_track) {
        const Gdiplus::RectF small_box(info_left * s, row_mid - small_cover * s / 2.f, small_cover * s, small_cover * s);
        draw_cover(g, small_box, small_cover_radius * s, cover);

        if (text) {
            const auto left_column = (w - mid_width * s) / 2.f;
            const auto text_left = small_box.GetRight() + info_gap * s;
            const auto text_width = left_column * 0.8f - (text_left - info_left * s);
            // 原本的排法換算成「離那排中線」：整組（歌名框 27、上 -2、下 -4，第二行上 1、框 24）上下置中
            const auto block = bar_title_box - 2.f - 4.f + 1.f + bar_sub_box;
            const auto default_title_top = -block / 2.f - 2.f;
            const auto title = resolve_line(layout_text.bar_title, bar_title_size, default_title_top, bar_title_box);
            const auto sub = resolve_line(
                layout_text.bar_sub, bar_sub_size, default_title_top + bar_title_box - 4.f + 1.f, bar_sub_box);
            draw_text(g, content.title, *text, text_style, title.size * s,
                Gdiplus::RectF(text_left, row_mid + title.top * s, text_width, title.box * s), text_bright,
                Gdiplus::StringAlignmentNear, title.tight);
            draw_text(g, content.bar_sub, *text, text_style, sub.size * s,
                Gdiplus::RectF(text_left, row_mid + sub.top * s, text_width, sub.box * s), text_bar_sub,
                Gdiplus::StringAlignmentNear, sub.tight);
        }
    }

    if (icons) {
        const auto icon_on = Gdiplus::Color(icon_alpha_on, text_bright, text_bright, text_bright);
        const auto icon_off = Gdiplus::Color(icon_alpha_off, text_bright, text_bright, text_bright);
        const auto cx = w / 2.f;

        draw_icon(g, glyph_shuffle, *icons, icon_size * s, cx - 123.f * s, row_mid, content.shuffle ? icon_on : icon_off);
        draw_icon(g, glyph_previous, *icons, icon_size * s, cx - 65.f * s, row_mid, icon_on);
        draw_icon(g, glyph_next, *icons, icon_size * s, cx + 65.f * s, row_mid, icon_on);
        draw_icon(g, content.repeat == 2 ? glyph_repeat_track : glyph_repeat_playlist, *icons, icon_size * s,
            cx + 123.f * s, row_mid, content.repeat ? icon_on : icon_off);

        const Gdiplus::SolidBrush disc(Gdiplus::Color(255, text_bright, text_bright, text_bright));
        g.FillEllipse(&disc, Gdiplus::RectF(cx - play_disc * s / 2.f, row_mid - play_disc * s / 2.f, play_disc * s, play_disc * s));
        draw_icon(g, content.playing ? glyph_pause : glyph_play, *icons, play_icon_size * s, cx + 3.f * s, row_mid + 1.f * s,
            Gdiplus::Color(255, 15, 15, 15));

        // 右邊：圖示模式時靜音那格是 Columns UI 的音量圖示（不在這裡畫）
        const auto icon_mode = volume_chip::time_col_right_dip() < 433;
        const auto after_mute = icon_mode ? 0.f : volume_bar_and_db;
        const auto mute_cx = w - (side_right_pad + after_mute + side_button / 2.f) * s;
        const auto stop_cx = w - (side_right_pad + after_mute + mute_margin + side_button + side_button / 2.f) * s;
        draw_icon(g, glyph_stop, *icons, play_icon_size * s, stop_cx, row_mid, icon_on);
        if (!icon_mode)
            draw_icon(g, glyph_volume, *icons, play_icon_size * s, mute_cx, row_mid, icon_on);
    }
}

void render(HWND page)
{
    RECT client{};
    GetClientRect(page, &client);
    const auto width = static_cast<int>(client.right);
    const auto height = static_cast<int>(client.bottom);
    if (width <= 0 || height <= 0)
        return;

    const auto content = gather();
    const auto layout = stage_layout(page);

    Gdiplus::Bitmap bitmap(width, height, PixelFormat32bppRGB);
    {
        Gdiplus::Graphics g(&bitmap);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintAntiAlias);
        g.SetInterpolationMode(Gdiplus::InterpolationModeHighQualityBicubic);
        g.SetPixelOffsetMode(Gdiplus::PixelOffsetModeHighQuality);
        draw_page(g, width, height, content, layout);
    }

    HBITMAP handle{};
    if (bitmap.GetHBITMAP(Gdiplus::Color(255, 0, 0, 0), &handle) != Gdiplus::Ok)
        return;
    g_bitmaps[page].reset(handle);
    InvalidateRect(page, nullptr, FALSE);

    if (!next_track_toast::gdiplus_fonts_ready() && !std::exchange(g_waiting_fonts, true)) {
        next_track_toast::when_gdiplus_fonts_ready([] {
            g_waiting_fonts = false;
            render_all();
        });
    }
}

void render_all()
{
    std::vector<HWND> pages;
    for (const auto& [wnd, bitmap] : g_bitmaps)
        pages.push_back(wnd);
    for (const auto wnd : pages)
        render(wnd);
}

void start_cover_load(const metadb_handle_ptr& track, int size_px)
{
    const auto generation = ++g_cover_generation;
    g_cover.reset();

    // 跟下一首提示卡片同一套：正面封面取中間的正方形；沒有就用 fb2k 的「沒封面佔位圖」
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
            if (generation != g_cover_generation)
                return;
            g_cover = result;
            render_all();
        });
    }).detach();
}

LRESULT CALLBACK wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        const auto dc = BeginPaint(wnd, &ps);
        if (const auto it = g_bitmaps.find(wnd); it != g_bitmaps.end() && it->second) {
            const auto memory = wil::unique_hdc(CreateCompatibleDC(dc));
            const auto previous = SelectObject(memory.get(), it->second.get());
            BitBlt(dc, ps.rcPaint.left, ps.rcPaint.top, ps.rcPaint.right - ps.rcPaint.left,
                ps.rcPaint.bottom - ps.rcPaint.top, memory.get(), ps.rcPaint.left, ps.rcPaint.top, SRCCOPY);
            SelectObject(memory.get(), previous);
        }
        EndPaint(wnd, &ps);
        return 0;
    }
    case WM_TIMER:
        if (wp == fade_timer_id) {
            const auto it = g_fades.find(wnd);
            if (it == g_fades.end()) {
                KillTimer(wnd, fade_timer_id);
                return 0;
            }
            const auto [start, duration] = it->second;
            const auto progress = std::min(1.0, static_cast<double>(GetTickCount64() - start) / duration);
            if (progress >= 1.0) {
                DestroyWindow(wnd);
                return 0;
            }
            // 先快後慢（同預覽頁的 ease-out）
            const auto eased = 1.0 - (1.0 - progress) * (1.0 - progress);
            SetLayeredWindowAttributes(wnd, 0, static_cast<BYTE>(std::lround(255.0 * (1.0 - eased))), LWA_ALPHA);
            return 0;
        }
        break;
    case WM_NCDESTROY:
        g_fades.erase(wnd);
        g_bitmaps.erase(wnd);
        if (g_bitmaps.empty()) {
            // 沒有頁面了：封面不留著，下次暫停再讀
            g_cover_track.release();
            g_cover.reset();
            ++g_cover_generation;
        }
        break;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

bool register_class()
{
    static const auto registered = [] {
        WNDCLASSEX window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.lpfnWndProc = wndproc;
        window_class.hInstance = core_api::get_my_instance();
        window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
        window_class.lpszClassName = window_class_name;
        return RegisterClassEx(&window_class) != 0;
    }();
    return registered;
}

// 面板在它父視窗裡的位置
RECT panel_rect(HWND panel)
{
    RECT rect{};
    GetWindowRect(panel, &rect);
    MapWindowPoints(HWND_DESKTOP, GetParent(panel), reinterpret_cast<POINT*>(&rect), 2);
    return rect;
}

// 暫停中換歌、暫停／繼續、停止：有頁面就重畫
class PlaybackCallback : public play_callback_static {
public:
    unsigned get_flags() override { return flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_pause; }

    void on_playback_new_track(metadb_handle_ptr) override { refresh(); }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        if (reason != play_control::stop_reason_starting_another)
            refresh();
    }
    void on_playback_pause(bool) override { refresh(); }

    void on_playback_starting(play_control::t_track_command, bool) override {}
    void on_playback_seek(double) override {}
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

private:
    static void refresh()
    {
        if (!g_bitmaps.empty())
            render_all();
    }
};

play_callback_static_factory_t<PlaybackCallback> playback_callback;

} // namespace

HWND create_over(HWND panel)
{
    if (!panel || !register_class())
        return nullptr;

    const auto rect = panel_rect(panel);
    // 分層子視窗（不透明度 255）：拿掉時才能淡出。設不了不透明度就拿掉分層，拿掉時改成直接銷毀
    const auto page = CreateWindowEx(WS_EX_LAYERED, window_class_name, L"", WS_CHILD | WS_CLIPSIBLINGS, rect.left,
        rect.top, rect.right - rect.left, rect.bottom - rect.top, GetParent(panel), nullptr, core_api::get_my_instance(),
        nullptr);
    if (!page)
        return nullptr;
    if (!SetLayeredWindowAttributes(page, 0, 255, LWA_ALPHA))
        SetWindowLongPtr(page, GWL_EXSTYLE, GetWindowLongPtr(page, GWL_EXSTYLE) & ~WS_EX_LAYERED);

    g_bitmaps[page];
    render(page);
    SetWindowPos(page, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
    return page;
}

void follow(HWND page, HWND panel)
{
    if (!IsWindow(page) || !IsWindow(panel))
        return;

    const auto target = panel_rect(panel);
    RECT current{};
    GetWindowRect(page, &current);
    MapWindowPoints(HWND_DESKTOP, GetParent(page), reinterpret_cast<POINT*>(&current), 2);
    if (EqualRect(&current, &target))
        return;

    const auto resized = current.right - current.left != target.right - target.left
        || current.bottom - current.top != target.bottom - target.top;
    SetWindowPos(page, HWND_TOP, target.left, target.top, target.right - target.left, target.bottom - target.top,
        SWP_NOACTIVATE);
    if (resized)
        render(page);
}

void fade_out(HWND page, UINT duration_ms)
{
    if (!IsWindow(page) || g_fades.contains(page))
        return;
    if (duration_ms == 0 || !(GetWindowLongPtr(page, GWL_EXSTYLE) & WS_EX_LAYERED)
        || !SetTimer(page, fade_timer_id, fade_frame_ms, nullptr)) {
        DestroyWindow(page);
        return;
    }
    g_fades[page] = {GetTickCount64(), duration_ms};
}

} // namespace cui::nocturne_static_page
