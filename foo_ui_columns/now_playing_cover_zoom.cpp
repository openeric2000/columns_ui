#include "pch.h"

#include <charconv>
#include <unordered_map>

#include "now_playing_cover_zoom.h"
#include "menu_items.h"
#include "next_track_toast.h"
#include "nocturne_common.h"
#include "nocturne_layered.h"
#include "nocturne_eslyric_overlay.h"
#include "nocturne_occlusion.h"
#include "nocturne_text.h"
#include "splitter.h"

// 展開頁大封面右下角的「看大圖」放大鈕，說明見 now_playing_cover_zoom.h

namespace cui::cover_zoom {

namespace {

constexpr wchar_t window_class_name[] = L"columns_ui_cover_zoom";

// 按鈕外觀（DIP）：照 2026-11-09 在 main.xml 試做、使用者看過位置的那顆
constexpr int button_size_dip = 44;
constexpr int button_inset_dip = 14;     // 離封面右緣、下緣
constexpr float icon_font_dip = 24;      // main.xml 的 font-size 18（pt）＝24 DIP
constexpr int stage_min_height_dip = 300; // main.xml 的 stage min-height：比這矮整個展開頁會藏起來

// 平常不搶封面（2026-11-09 使用者看了 .45 深色圓底、再淡的圓底都說還是一圈很明顯，最後定案「平常不要圓底、只留雙箭頭」）：
// 平常只畫箭頭（白 .24），底下墊一層往右下偏 1 DIP 的淡黑陰影，白色或很淺的封面上才認得出來；
// 滑過、按下才出現深色圓底（.59／.71）與全白箭頭
// 2026-11-11 使用者說滑過時也太明顯：圓底 .59→.18、箭頭全白→.59（按下圓底 .71→.27、箭頭 .75）；淡陰影一直都畫
// 2026-11-23 使用者說平常（沒滑過）還要再淡一點：箭頭 .24→.16、陰影 .18→.12（陰影滑過時也照畫；滑過、按下的圓底與箭頭不變）
const Gdiplus::Color disc_hot_colour(46, 0, 0, 0);
const Gdiplus::Color disc_pressed_colour(70, 0, 0, 0);
const Gdiplus::Color icon_colour(40, 241, 241, 241);
const Gdiplus::Color icon_shadow_colour(30, 0, 0, 0);
const Gdiplus::Color icon_hot_colour(150, 255, 255, 255);
const Gdiplus::Color icon_pressed_colour(190, 255, 255, 255);

// 出現時淡入（2026-11-09 使用者回報：展開頁滑完停住的那一格按鈕才突然冒出來，像彈一下）。
// 展開動畫是一張往上滑的截圖，截圖時按鈕還藏著，所以按鈕沒辦法跟著滑上來；改成停住後用這段時間淡入
constexpr auto fade_in_duration = std::chrono::milliseconds(180);
constexpr UINT_PTR fade_timer_id = 1;
constexpr UINT fade_timer_interval_ms = 10;

using nocturne_common::dip;
using nocturne_common::dip_f;

// 跟 volume_chip.cpp 同一套：draw 畫好的內容用 UpdateLayeredWindow 貼到 wnd（32 位元預乘 alpha 的 DIB）；
// opacity 是整個視窗再乘上的不透明度（淡入用，0～255）
// （2026-12-01 起用 nocturne_layered.h 那份）
void present_layered(HWND wnd, int width, int height, BYTE opacity, const std::function<void(Gdiplus::Graphics&)>& draw)
{
    nocturne_layered::present_drawn(wnd, nullptr, width, height, opacity, draw);
}

// 圖示字型：Windows 10 是 Segoe MDL2 Assets，Windows 11 還有 Segoe Fluent Icons。建一次放著不釋放（GDI+ 關閉後才釋放會出錯）
const Gdiplus::FontFamily* icon_family()
{
    static const Gdiplus::FontFamily* family = []() -> const Gdiplus::FontFamily* {
        for (const auto name : {L"Segoe MDL2 Assets", L"Segoe Fluent Icons"}) {
            auto* candidate = new Gdiplus::FontFamily(name);
            if (candidate->GetLastStatus() == Gdiplus::Ok)
                return candidate;
            delete candidate;
        }
        return nullptr;
    }();
    return family;
}

// ---- main.xml 裡的封面位置標記 ----
// <!-- nocturne-cover-zoom: left=472 cover=600 gap=24 info=190 -->；數字是 DIP，加 % 是展開頁寬度的百分比，
// 加 %h 是展開頁高度的百分比（2026-11-12：169 封面改照高度算，縮放比例大時才不會頂到播放列）
// 版面檔位置跟 volume_chip.cpp 相同；檔案最後修改時間變了才重讀，而且最多每秒檢查一次
struct Length {
    double value{};
    bool percent{};
    bool of_height{}; // percent 為 true 時才有意義：true＝展開頁高的百分比
};

// 把標記的長度換成實際像素（展開頁寬高也是實際像素）
int resolve_length(const Length& length, int stage_width, int stage_height)
{
    if (!length.percent)
        return uih::scale_dpi_value(static_cast<int>(std::lround(length.value)));
    const auto base = length.of_height ? stage_height : stage_width;
    return static_cast<int>(std::lround(base * length.value / 100.0));
}

struct CoverGeometry {
    bool valid{};
    Length left;
    Length cover;
    Length gap;
    Length info;
    // 歌詞欄（2026-11-11）：lyrics-left＝展開頁左緣到歌詞欄、lyrics-right＝歌詞欄右緣到展開頁右緣；
    // vu-width（可省略）＝VU 表最寬多少。給 VU 表模式的位置與歌詞防誤拖的蓋層用
    bool has_lyrics{};
    Length lyrics_left;
    Length lyrics_right;
    bool has_vu_width{};
    Length vu_width;
    // lyrics-split（2026-11-12）：歌詞＋VU 表／頻譜時，歌詞那塊佔展開頁高的百分比
    bool has_lyrics_split{};
    Length lyrics_split;
    // vu-left／vu-right（2026-11-12，可省略）：單獨 VU 表／頻譜模式改照這一欄放，不跟歌詞欄綁在一起
    // （219 使用者要歌詞往右、VU 維持原位）。沒寫時照歌詞欄
    bool has_vu_column{};
    Length vu_left;
    Length vu_right;
    // solo-cover／solo-info（2026-11-12，可省略）：純封面模式的大封面邊長、封面下面（gap 之後）歌名＋藝人的排版高度。
    // 大封面水平置中、封面＋gap＋solo-info 在展開頁垂直置中；有寫才在純封面模式顯示放大鈕
    bool has_solo{};
    Length solo_cover;
    Length solo_info;
    // compact-cover／compact-gap／compact-info（2026-11-14，可省略）：封面下方資訊選「精簡」（只留規格列）時的
    // 封面邊長、封面到規格列、規格列的排版高度。三個都寫了才算數，沒寫時精簡也照上面的 cover／gap／info
    bool has_compact{};
    Length compact_cover;
    Length compact_gap;
    Length compact_info;
    // compact-vu-left／compact-vu-right（2026-11-15，可省略）：精簡時封面變大，VU 欄改用這組（兩個都寫了才算數）；
    // 單獨 VU 表／頻譜與歌詞＋VU 表／頻譜都照這欄置中，切換模式時錶不會左右跳
    bool has_compact_vu{};
    Length compact_vu_left;
    Length compact_vu_right;
    // column／compact-column（2026-12-10，可省略）：歌詞模式左欄（封面那欄）的寬，欄從 left 開始。
    // 封面照高算、欄照寬算，視窗偏寬時封面會比欄寬；ESLyric 這時把封面放在欄中間，這裡跟著置中。
    // 精簡沒寫 compact-column 時不借用 column，當作沒寫（照舊從 left 開始）
    bool has_column{};
    Length column;
    bool has_compact_column{};
    Length compact_column;
    // 靜態頁面的字（2026-12-14，可省略；見 cover_zoom::LayoutText）
    LayoutText text;
};

// 標記裡字的值：DIP、可以是負的、可以有小數（不認 % 與 %h）
std::optional<float> parse_dip(std::string_view text)
{
    double value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || !std::isfinite(value))
        return {};
    return static_cast<float>(value);
}

// main.xml 裡 <props id="txt" font-family="…"> 的字型名稱；找不到傳回空字串
std::wstring parse_text_font(const std::string& text)
{
    const auto props = text.find("<props id=\"txt\"");
    if (props == std::string::npos)
        return {};
    const auto tag_end = text.find('>', props);
    constexpr std::string_view attribute = "font-family=\"";
    const auto start = text.find(attribute, props);
    if (start == std::string::npos || (tag_end != std::string::npos && start > tag_end))
        return {};
    const auto value_start = start + attribute.size();
    const auto value_end = text.find('"', value_start);
    if (value_end == std::string::npos)
        return {};
    return pfc::stringcvt::string_wide_from_utf8(text.substr(value_start, value_end - value_start).c_str()).get_ptr();
}

std::wstring layout_file_path()
{
    const pfc::string8 native = ::filesystem::g_get_native_path(core_api::get_profile_path());
    return std::wstring(pfc::stringcvt::string_wide_from_utf8(native.c_str()).get_ptr())
        + L"\\eslyric-data\\layout\\fb2k-modern\\main.xml";
}

std::optional<Length> parse_length(std::string_view text)
{
    Length length;
    if (text.size() >= 2 && text.substr(text.size() - 2) == "%h") {
        length.percent = true;
        length.of_height = true;
        text.remove_suffix(2);
    } else if (!text.empty() && text.back() == '%') {
        length.percent = true;
        text.remove_suffix(1);
    }

    double value{};
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value);
    if (error != std::errc{} || end != text.data() + text.size() || value < 0)
        return {};

    length.value = value;
    return length;
}

CoverGeometry parse_geometry(const std::string& text)
{
    constexpr std::string_view marker = "nocturne-cover-zoom:";
    const auto start = text.find(marker);
    if (start == std::string::npos)
        return {};

    const auto end = text.find("-->", start);
    const std::string_view body(text.data() + start + marker.size(),
        (end == std::string::npos ? text.size() : end) - start - marker.size());

    CoverGeometry geometry;
    bool has_left{}, has_cover{}, has_gap{}, has_info{}, has_lyrics_left{}, has_lyrics_right{}, has_vu_left{}, has_vu_right{},
        has_solo_cover{}, has_solo_info{}, has_compact_cover{}, has_compact_gap{}, has_compact_info{},
        has_compact_vu_left{}, has_compact_vu_right{};
    size_t pos = 0;

    while (pos < body.size()) {
        while (pos < body.size() && std::isspace(static_cast<unsigned char>(body[pos])))
            ++pos;
        const auto token_end = std::min(body.find_first_of(" \t\r\n", pos), body.size());
        const auto token = body.substr(pos, token_end - pos);
        pos = token_end;

        const auto equals = token.find('=');
        if (equals == std::string_view::npos)
            continue;

        const auto key = token.substr(0, equals);

        // 靜態頁面的字（2026-12-14）：數字可以是負的，另外解析
        const std::pair<std::string_view, std::optional<float>*> text_keys[] = {
            {"solo-title-size", &geometry.text.solo_title.size}, {"solo-title-top", &geometry.text.solo_title.top},
            {"solo-sub-size", &geometry.text.solo_sub.size}, {"solo-sub-top", &geometry.text.solo_sub.top},
            {"bar-title-size", &geometry.text.bar_title.size}, {"bar-title-top", &geometry.text.bar_title.top},
            {"bar-sub-size", &geometry.text.bar_sub.size}, {"bar-sub-top", &geometry.text.bar_sub.top}};
        if (const auto it = std::ranges::find(text_keys, key, &std::pair<std::string_view, std::optional<float>*>::first);
            it != std::end(text_keys)) {
            if (const auto number = parse_dip(token.substr(equals + 1));
                number && (!key.ends_with("-size") || *number > 0))
                *it->second = *number;
            continue;
        }

        const auto value = parse_length(token.substr(equals + 1));
        if (!value)
            continue;

        if (key == "left") {
            geometry.left = *value;
            has_left = true;
        } else if (key == "cover") {
            geometry.cover = *value;
            has_cover = true;
        } else if (key == "gap") {
            geometry.gap = *value;
            has_gap = true;
        } else if (key == "info") {
            geometry.info = *value;
            has_info = true;
        } else if (key == "lyrics-left") {
            geometry.lyrics_left = *value;
            has_lyrics_left = true;
        } else if (key == "lyrics-right") {
            geometry.lyrics_right = *value;
            has_lyrics_right = true;
        } else if (key == "vu-width") {
            geometry.vu_width = *value;
            geometry.has_vu_width = geometry.vu_width.value > 0;
        } else if (key == "lyrics-split") {
            geometry.lyrics_split = *value;
            geometry.has_lyrics_split = value->percent && value->value > 10 && value->value < 90;
        } else if (key == "vu-left") {
            geometry.vu_left = *value;
            has_vu_left = true;
        } else if (key == "vu-right") {
            geometry.vu_right = *value;
            has_vu_right = true;
        } else if (key == "solo-cover") {
            geometry.solo_cover = *value;
            has_solo_cover = true;
        } else if (key == "solo-info") {
            geometry.solo_info = *value;
            has_solo_info = true;
        } else if (key == "compact-cover") {
            geometry.compact_cover = *value;
            has_compact_cover = true;
        } else if (key == "compact-gap") {
            geometry.compact_gap = *value;
            has_compact_gap = true;
        } else if (key == "compact-info") {
            geometry.compact_info = *value;
            has_compact_info = true;
        } else if (key == "compact-vu-left") {
            geometry.compact_vu_left = *value;
            has_compact_vu_left = true;
        } else if (key == "compact-vu-right") {
            geometry.compact_vu_right = *value;
            has_compact_vu_right = true;
        } else if (key == "column") {
            geometry.column = *value;
            geometry.has_column = value->value > 0;
        } else if (key == "compact-column") {
            geometry.compact_column = *value;
            geometry.has_compact_column = value->value > 0;
        }
    }

    geometry.valid = has_left && has_cover && has_gap && has_info && geometry.cover.value > 0;
    geometry.has_lyrics = has_lyrics_left && has_lyrics_right;
    geometry.has_vu_column = has_vu_left && has_vu_right;
    geometry.has_solo = has_solo_cover && has_solo_info && geometry.solo_cover.value > 0;
    geometry.has_compact = has_compact_cover && has_compact_gap && has_compact_info && geometry.compact_cover.value > 0;
    geometry.has_compact_vu = has_compact_vu_left && has_compact_vu_right;
    return geometry;
}

// 歌詞模式左欄現在用哪一組：封面下方資訊選精簡、而且標記有精簡值時用 compact-*，否則用 cover／gap／info
struct CoverColumn {
    Length cover;
    Length gap;
    Length info;
    bool has_width{}; // 有寫這組的欄寬（column 或 compact-column）
    Length width;
};

CoverColumn active_cover_column(const CoverGeometry& geometry)
{
    if (geometry.has_compact && compact_info.get())
        return {geometry.compact_cover, geometry.compact_gap, geometry.compact_info, geometry.has_compact_column,
            geometry.compact_column};
    return {geometry.cover, geometry.gap, geometry.info, geometry.has_column, geometry.column};
}

struct GeometryProbe {
    CoverGeometry geometry;
    bool read{};
    FILETIME stamp{};
    ULONGLONG checked_at{};
};
GeometryProbe g_probe;

const CoverGeometry& layout_geometry()
{
    const auto now = GetTickCount64();
    if (g_probe.read && now - g_probe.checked_at < 1000)
        return g_probe.geometry;
    g_probe.checked_at = now;

    try {
        const auto path = layout_file_path();
        WIN32_FILE_ATTRIBUTE_DATA info{};
        if (!GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info)) {
            g_probe.read = true;
            g_probe.geometry = {};
            return g_probe.geometry;
        }
        if (g_probe.read && CompareFileTime(&info.ftLastWriteTime, &g_probe.stamp) == 0)
            return g_probe.geometry;

        std::string text;
        FILE* file{};
        if (_wfopen_s(&file, path.c_str(), L"rb") == 0 && file) {
            char buffer[8192];
            size_t read{};
            while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0 && text.size() < (size_t{4} << 20))
                text.append(buffer, read);
            fclose(file);
            g_probe.geometry = parse_geometry(text);
            g_probe.geometry.text.font_family = parse_text_font(text);
        } else {
            g_probe.geometry = {};
        }
        g_probe.stamp = info.ftLastWriteTime;
        g_probe.read = true;
    }
    catch (...) {
        g_probe.read = true;
        g_probe.geometry = {};
    }
    return g_probe.geometry;
}

void open_cover_viewer()
{
    metadb_handle_ptr track;
    if (!playback_control::get()->get_now_playing(track))
        return;

    if (fb2k::imageViewer::ptr api; fb2k::imageViewer::tryGet(api))
        api->load_and_show(core_api::get_main_window(), pfc::list_single_ref_t<metadb_handle_ptr>(track),
            album_art_ids::cover_front);
}

class Button;

std::vector<Button*>& live_buttons()
{
    static std::vector<Button*> buttons;
    return buttons;
}

class Button {
public:
    static LRESULT CALLBACK s_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp);
    static Button* from(HWND wnd) { return reinterpret_cast<Button*>(GetWindowLongPtr(wnd, GWLP_USERDATA)); }

    void set_bar_rect(const RECT& rect) { m_bar_rect = rect; }
    // 給排版批次（defer_layout）用：視窗該放的位置（分割面板座標），空矩形＝要藏起來
    RECT target_rect() const { return compute_layout(); }

    void apply_layout()
    {
        const auto target = compute_layout();

        if (IsRectEmpty(&target)) {
            stop_fade();
            if (IsWindowVisible(m_wnd))
                ShowWindow(m_wnd, SW_HIDE);
            reset_mouse_state();
            return;
        }

        // 從藏著變成顯示：先放好位置、貼上全透明的第一格再顯示，然後淡入。
        // 先貼再顯示也避免露出上次藏起來前留下的畫面（例如當時是滑過的深色圓底）
        if (!IsWindowVisible(m_wnd)) {
            m_opacity = 0;
            m_fade_start = std::chrono::steady_clock::now();
            SetWindowPos(m_wnd, HWND_TOP, target.left, target.top, target.right - target.left,
                target.bottom - target.top, SWP_NOACTIVATE);
            render(true);
            SetWindowPos(m_wnd, HWND_TOP, 0, 0, 0, 0, SWP_NOMOVE | SWP_NOSIZE | SWP_NOACTIVATE | SWP_SHOWWINDOW);
            SetTimer(m_wnd, fade_timer_id, fade_timer_interval_ms, nullptr);
            return;
        }

        RECT current{};
        GetWindowRect(m_wnd, &current);
        MapWindowPoints(HWND_DESKTOP, GetParent(m_wnd), reinterpret_cast<POINT*>(&current), 2);

        if (!EqualRect(&current, &target)) {
            SetWindowPos(m_wnd, HWND_TOP, target.left, target.top, target.right - target.left,
                target.bottom - target.top, SWP_NOACTIVATE);
        }

        render();
    }

    // force：視窗還藏著也貼（顯示前先準備好第一格）
    void render(bool force = false)
    {
        if (!m_wnd || (!force && !IsWindowVisible(m_wnd)))
            return;

        RECT client{};
        GetClientRect(m_wnd, &client);
        if (client.right <= 0 || client.bottom <= 0)
            return;

        present_layered(m_wnd, client.right, client.bottom, m_opacity,
            [&](Gdiplus::Graphics& g) { draw(g, client.right, client.bottom); });
    }

private:
    // 淡入的每一格：ease-out（一開始變化快、最後慢慢到全不透明）
    void step_fade()
    {
        const auto elapsed = std::chrono::steady_clock::now() - m_fade_start;
        const auto progress = std::clamp(
            std::chrono::duration<double>(elapsed) / std::chrono::duration<double>(fade_in_duration), 0.0, 1.0);
        const auto eased = 1.0 - (1.0 - progress) * (1.0 - progress);
        m_opacity = static_cast<BYTE>(std::lround(255.0 * eased));
        render();
        if (progress >= 1.0)
            KillTimer(m_wnd, fade_timer_id);
    }

    void stop_fade()
    {
        KillTimer(m_wnd, fade_timer_id);
        m_opacity = 255;
    }

    RECT compute_layout() const
    {
        if (m_bar_rect.right <= m_bar_rect.left)
            return {};

        // 主視窗被蓋住、墊著靜態頁面時藏起來（2026-12-09，nocturne_occlusion）
        if (nocturne_occlusion::hides_overlays())
            return {};

        // 展開頁完全展開（動畫與截圖都結束）才顯示；收合、動畫中都藏起來
        RECT stage_screen{};
        HWND owner{};
        if (!panels::splitter::FlatSplitterPanel::s_get_now_playing_stage(stage_screen, owner))
            return {};

        // 純封面模式（2026-11-12 使用者要求跟封面＋歌詞一樣用右下角小按鈕看大圖）：位置照標記的 solo-cover／solo-info，
        // 沒寫就不顯示（舊版面靠點封面開大圖）。資訊卡（樣式 3）沒有封面，不顯示；
        // 純封面模式 2026-11-22 起也能點封面切資訊卡，所以不分模式
        const auto solo = main_menu::get_now_playing_mode() == main_menu::NowPlayingMode::cover;
        if (main_menu::get_now_playing_style() == 3)
            return {};

        // GDI+ 字型表還在背景暖機時不在主執行緒建字型（同音量圖示），暖機做完會重排
        if (!next_track_toast::gdiplus_fonts_ready())
            return {};

        // 展開頁＝分割面板扣掉底部播放列那一段（播放列視窗跟分割面板一樣大、在 (0, 0)）
        const auto stage_width = m_bar_rect.right - m_bar_rect.left;
        const auto stage_height = m_bar_rect.top;
        // 封面比欄寬時（169 系列 16:9）照看得到的那一塊放，不然按鈕右緣會凸出 ESLyric 露出的封面（2026-12-14）
        const auto cover_rect = solo ? solo_cover_rect_in_stage(stage_width, stage_height)
                                     : cover_visible_rect_in_stage(stage_width, stage_height);
        if (!cover_rect)
            return {};

        const auto cover = cover_rect->right - cover_rect->left;
        const auto size = dip(button_size_dip);
        const auto inset = dip(button_inset_dip);

        // 封面太小就不顯示按鈕
        if (cover < size + 2 * inset)
            return {};

        const auto right = m_bar_rect.left + cover_rect->right - inset;
        const auto bottom = cover_rect->bottom - inset;
        return {right - size, bottom - size, right, bottom};
    }

    void draw(Gdiplus::Graphics& g, int width, int height) const
    {
        // 幾乎看不見的底（透明度 1/255）：圓以外的四個角也收得到滑鼠，點了不會穿過去切到資訊卡
        {
            const Gdiplus::SolidBrush hit_brush(Gdiplus::Color(1, 0, 0, 0));
            g.FillRectangle(&hit_brush, 0, 0, width, height);
        }

        const auto lit = m_hot || m_pressed;

        // 圓底只在滑過、按下時畫
        if (lit) {
            const Gdiplus::SolidBrush brush(m_pressed ? disc_pressed_colour : disc_hot_colour);
            g.FillEllipse(&brush, 0.f, 0.f, static_cast<float>(width), static_cast<float>(height));
        }

        const auto family = icon_family();
        if (!family)
            return;

        const Gdiplus::Font font(family, dip_f(icon_font_dip), Gdiplus::FontStyleRegular, Gdiplus::UnitPixel);
        Gdiplus::StringFormat format(Gdiplus::StringFormat::GenericTypographic());
        format.SetAlignment(Gdiplus::StringAlignmentCenter);
        format.SetLineAlignment(Gdiplus::StringAlignmentCenter);
        format.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap | Gdiplus::StringFormatFlagsNoClip);
        const Gdiplus::RectF box(0.f, 0.f, static_cast<float>(width), static_cast<float>(height));

        // 先畫淡黑陰影，亮色封面上才看得出箭頭（滑過時圓底也很淡，所以一直都畫）
        {
            const auto offset = dip_f(1.f);
            const Gdiplus::SolidBrush shadow(icon_shadow_colour);
            g.DrawString(L"\xE740", -1, &font, Gdiplus::RectF(box.X + offset, box.Y + offset, box.Width, box.Height),
                &format, &shadow);
        }

        const Gdiplus::SolidBrush brush(m_pressed ? icon_pressed_colour : (lit ? icon_hot_colour : icon_colour));
        // E740＝全螢幕（四角往外的箭頭）
        g.DrawString(L"\xE740", -1, &font, box, &format, &brush);
    }

    void reset_mouse_state()
    {
        m_hot = false;
        m_pressed = false;
        m_tracking = false;
    }

    void create_tooltip()
    {
        m_tooltip = CreateWindowEx(WS_EX_TOPMOST | WS_EX_TRANSPARENT, TOOLTIPS_CLASS, nullptr, WS_POPUP | TTS_NOPREFIX | TTS_ALWAYSTIP,
            CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, CW_USEDEFAULT, m_wnd, nullptr, core_api::get_my_instance(), nullptr);
        if (!m_tooltip)
            return;

        TOOLINFO tool{};
        tool.cbSize = sizeof(tool);
        tool.uFlags = TTF_IDISHWND | TTF_SUBCLASS;
        tool.hwnd = m_wnd;
        tool.uId = reinterpret_cast<UINT_PTR>(m_wnd);
        tool.lpszText = const_cast<wchar_t*>(nocturne_text::cover_zoom_tooltip);
        SendMessage(m_tooltip, TTM_ADDTOOL, 0, reinterpret_cast<LPARAM>(&tool));
    }

    LRESULT on_message(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
    {
        switch (msg) {
        case WM_NCCREATE:
            m_wnd = wnd;
            SetWindowLongPtr(wnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
            live_buttons().push_back(this);
            break;
        case WM_CREATE:
            create_tooltip();
            break;
        case WM_NCDESTROY: {
            if (m_tooltip)
                DestroyWindow(std::exchange(m_tooltip, nullptr));
            auto& buttons = live_buttons();
            buttons.erase(std::remove(buttons.begin(), buttons.end(), this), buttons.end());
            SetWindowLongPtr(wnd, GWLP_USERDATA, 0);
            delete this;
            return DefWindowProc(wnd, msg, wp, lp);
        }
        case WM_ERASEBKGND:
            return 1;
        case WM_TIMER:
            if (wp == fade_timer_id) {
                step_fade();
                return 0;
            }
            break;
        case WM_PAINT: {
            // 分層視窗的畫面由 render() 貼上去，這裡只要把更新區域標成已處理
            PAINTSTRUCT ps{};
            BeginPaint(wnd, &ps);
            EndPaint(wnd, &ps);
            return 0;
        }
        case WM_MOUSEMOVE:
            if (!m_tracking) {
                TRACKMOUSEEVENT tme{sizeof(tme), TME_LEAVE, wnd, 0};
                if (TrackMouseEvent(&tme))
                    m_tracking = true;
            }
            if (!m_hot) {
                m_hot = true;
                render();
            }
            return 0;
        case WM_MOUSELEAVE:
            m_tracking = false;
            // 按著滑鼠時（有捕捉）游標可能先跑到外面，放開時再依實際位置判斷
            if (!m_pressed) {
                m_hot = false;
                render();
            }
            return 0;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            m_pressed = true;
            SetCapture(wnd);
            render();
            return 0;
        case WM_LBUTTONUP: {
            const auto was_pressed = std::exchange(m_pressed, false);
            if (GetCapture() == wnd)
                ReleaseCapture();

            RECT client{};
            GetClientRect(wnd, &client);
            const POINT pt{GET_X_LPARAM(lp), GET_Y_LPARAM(lp)};

            POINT cursor{};
            GetCursorPos(&cursor);
            m_hot = WindowFromPoint(cursor) == wnd;
            render();

            if (was_pressed && PtInRect(&client, pt))
                open_cover_viewer();
            return 0;
        }
        case WM_CAPTURECHANGED:
            if (m_pressed) {
                m_pressed = false;
                render();
            }
            break;
        case WM_SETCURSOR:
            SetCursor(LoadCursor(nullptr, IDC_HAND));
            return TRUE;
        }

        return DefWindowProc(wnd, msg, wp, lp);
    }

    HWND m_wnd{};
    HWND m_tooltip{};
    RECT m_bar_rect{};
    BYTE m_opacity{255};
    std::chrono::steady_clock::time_point m_fade_start{};
    bool m_hot{};
    bool m_tracking{};
    bool m_pressed{};
};

LRESULT CALLBACK Button::s_wndproc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    Button* button = from(wnd);

    if (msg == WM_NCCREATE) {
        button = new Button();
        return button->on_message(wnd, msg, wp, lp);
    }

    if (!button)
        return DefWindowProc(wnd, msg, wp, lp);

    return button->on_message(wnd, msg, wp, lp);
}

} // namespace

// 改了：ESLyric 重算 %cui_expanded_compact%（main.xml 換左欄），放大鈕、歌詞防誤拖蓋層、VU 表照新的封面位置重排。
// 排到主執行緒再做（設定值載入時也可能呼叫這個回呼，那時服務還沒就緒）
fbh::ConfigBool compact_info(GUID{0xaa4b780a, 0x471d, 0x4b68, {0xbd, 0x02, 0x13, 0x6d, 0xb3, 0x59, 0xb9, 0xe7}},
    compact_info_default, [](bool, bool, std::optional<uint32_t>) {
        fb2k::inMainThread([] {
            main_menu::refresh_layout_fields();
            panels::splitter::FlatSplitterPanel::s_refresh_now_playing();
        });
    });

std::optional<RECT> cover_rect_in_stage(int stage_width, int stage_height)
{
    const auto& geometry = layout_geometry();
    if (!geometry.valid || stage_width <= 0 || stage_height < dip(stage_min_height_dip))
        return {};

    const auto resolve = [stage_width, stage_height](const Length& length) {
        return resolve_length(length, stage_width, stage_height);
    };

    // 封面＋gap＋info 這一整組在展開頁垂直置中（main.xml 的 disc 容器 justify=middle）；精簡時是封面＋規格列那組
    const auto column = active_cover_column(geometry);
    const auto cover = resolve(column.cover);
    auto cover_left = resolve(geometry.left);
    const auto group_height = cover + resolve(column.gap) + resolve(column.info);
    const auto cover_top = (stage_height - group_height) / 2;

    // 封面比欄寬時 ESLyric 把封面放在欄中間（anchor=left 的子元件比容器寬時改成置中；ESLyric 沒有文件，
    // 2026-12-10 從 169 量到的位移反推：(860−816)÷2＝22 px），這裡跟著往左移；沒比欄寬照舊靠左
    if (column.has_width) {
        const auto column_width = resolve(column.width);
        if (cover > column_width)
            cover_left += (column_width - cover) / 2;
    }

    // 跑出展開頁（視窗太小）就當作沒有
    if (cover <= 0 || cover_left < 0 || cover_left + cover > stage_width || cover_top < 0
        || cover_top + cover > stage_height)
        return {};

    return RECT{cover_left, cover_top, cover_left + cover, cover_top + cover};
}

std::optional<RECT> cover_visible_rect_in_stage(int stage_width, int stage_height)
{
    auto cover = cover_rect_in_stage(stage_width, stage_height);
    if (!cover)
        return {};

    // 封面比欄寬時 ESLyric 只露出欄裡那一段（2026-12-14 Step 1 實測：169 精簡 860 px 的封面在 816 px 的欄裡，左右各切 22 px，
    // 邊界跟欄差不到 1 px；圖不縮放，四角是圓角，陰影沿著這一塊畫）。欄從 left 開始、寬照 column／compact-column
    const auto& geometry = layout_geometry();
    const auto column = active_cover_column(geometry);
    if (column.has_width) {
        const auto column_left = resolve_length(geometry.left, stage_width, stage_height);
        const auto column_right = column_left + resolve_length(column.width, stage_width, stage_height);
        cover->left = std::max(cover->left, static_cast<LONG>(column_left));
        cover->right = std::min(cover->right, static_cast<LONG>(column_right));
        if (cover->right <= cover->left)
            return {};
    }
    return cover;
}

LayoutText layout_text()
{
    return layout_geometry().text;
}

std::optional<RECT> solo_cover_rect_in_stage(int stage_width, int stage_height)
{
    const auto& geometry = layout_geometry();
    if (!geometry.valid || !geometry.has_solo || stage_width <= 0 || stage_height < dip(stage_min_height_dip))
        return {};

    const auto resolve = [stage_width, stage_height](const Length& length) {
        return resolve_length(length, stage_width, stage_height);
    };

    // 大封面水平置中；封面＋gap＋solo-info 在展開頁垂直置中（main.xml 的 stage-solo justify=middle）
    const auto cover = resolve(geometry.solo_cover);
    const auto cover_left = (stage_width - cover) / 2;
    const auto group_height = cover + resolve(geometry.gap) + resolve(geometry.solo_info);
    const auto cover_top = (stage_height - group_height) / 2;

    if (cover <= 0 || cover_left < 0 || cover_top < 0 || cover_top + cover > stage_height)
        return {};

    return RECT{cover_left, cover_top, cover_left + cover, cover_top + cover};
}

std::optional<int> info_top_in_stage(int stage_width, int stage_height)
{
    const auto cover = cover_rect_in_stage(stage_width, stage_height);
    if (!cover)
        return {};
    const auto column = active_cover_column(layout_geometry());
    const auto gap = resolve_length(column.gap, stage_width, stage_height);
    return static_cast<int>(cover->bottom) + gap;
}

std::optional<int> info_bottom_in_stage(int stage_width, int stage_height)
{
    const auto cover = cover_rect_in_stage(stage_width, stage_height);
    if (!cover)
        return {};
    const auto column = active_cover_column(layout_geometry());
    const auto resolve = [stage_width, stage_height](const Length& length) {
        return resolve_length(length, stage_width, stage_height);
    };
    return static_cast<int>(cover->bottom) + resolve(column.gap) + resolve(column.info);
}

std::optional<std::pair<int, int>> meter_band_in_stage(int stage_width, int stage_height)
{
    const auto top = info_top_in_stage(stage_width, stage_height);
    const auto bottom = info_bottom_in_stage(stage_width, stage_height);
    if (!top || !bottom)
        return {};
    const auto& geometry = layout_geometry();
    if (!(geometry.has_compact && compact_info.get()))
        return std::make_pair(*top, *bottom);
    const auto detail_height = resolve_length(geometry.info, stage_width, stage_height);
    if (detail_height <= *bottom - *top)
        return std::make_pair(*top, *bottom);
    return std::make_pair(*bottom - detail_height, *bottom);
}

std::optional<RECT> lyrics_column_in_stage(int stage_width, int stage_height)
{
    const auto& geometry = layout_geometry();
    if (!geometry.has_lyrics || stage_width <= 0 || stage_height < dip(stage_min_height_dip))
        return {};

    const auto resolve = [stage_width, stage_height](const Length& length) {
        return resolve_length(length, stage_width, stage_height);
    };

    const auto left = resolve(geometry.lyrics_left);
    const auto right = stage_width - resolve(geometry.lyrics_right);
    if (left < 0 || right - left < dip(40))
        return {};

    return RECT{left, 0, right, stage_height};
}

int lyrics_split_y(int stage_height)
{
    const auto& geometry = layout_geometry();
    const auto percent = geometry.has_lyrics_split ? geometry.lyrics_split.value : 56.0;
    return static_cast<int>(std::lround(stage_height * percent / 100.0));
}

std::optional<RECT> vu_column_in_stage(int stage_width, int stage_height)
{
    const auto& geometry = layout_geometry();
    if (!geometry.has_vu_column || !lyrics_column_in_stage(stage_width, stage_height))
        return {};
    const auto resolve = [stage_width, stage_height](const Length& length) {
        return resolve_length(length, stage_width, stage_height);
    };
    // 精簡時封面比較大，有寫 compact-vu-left／compact-vu-right 就改用那組（2026-11-15）
    const bool compact = geometry.has_compact && geometry.has_compact_vu && compact_info.get();
    const auto left = resolve(compact ? geometry.compact_vu_left : geometry.vu_left);
    const auto right = stage_width - resolve(compact ? geometry.compact_vu_right : geometry.vu_right);
    if (left < 0 || right - left < dip(40))
        return {};
    return RECT{left, 0, right, stage_height};
}

std::optional<RECT> vu_rect_in_stage(int stage_width, int stage_height)
{
    auto column = lyrics_column_in_stage(stage_width, stage_height);
    if (!column)
        return {};

    const auto& geometry = layout_geometry();
    // 標記有 vu-left／vu-right 時，單獨 VU 表／頻譜改照這一欄放（歌詞欄另外調不會連動）
    if (const auto vu_column = vu_column_in_stage(stage_width, stage_height))
        column = vu_column;
    auto width = static_cast<int>(column->right - column->left);
    if (geometry.has_vu_width) {
        const auto cap = resolve_length(geometry.vu_width, stage_width, stage_height);
        width = std::min(width, cap);
    }

    // 高度照 VU 表外觀 Modern antonyb 的比例 830×199（同 2026-11-07 拿掉的樣式 2）；在展開頁垂直置中、靠歌詞欄左緣（歌詞也是靠左）
    const auto height = MulDiv(width, 199, 830);
    if (width <= 0 || height <= 0 || height > stage_height)
        return {};

    const auto top = (stage_height - height) / 2;
    return RECT{column->left, top, column->left + width, top + height};
}

void refresh_layouts()
{
    for (const auto button : live_buttons())
        button->apply_layout();
}

HWND create(HWND parent)
{
    static const auto class_registered = [] {
        WNDCLASSEX window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
        window_class.lpfnWndProc = Button::s_wndproc;
        window_class.hInstance = core_api::get_my_instance();
        window_class.hCursor = LoadCursor(nullptr, IDC_HAND);
        window_class.lpszClassName = window_class_name;
        return RegisterClassEx(&window_class) != 0;
    }();

    if (!class_registered)
        return nullptr;

    const auto wnd = CreateWindowEx(WS_EX_LAYERED, window_class_name, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0, parent,
        nullptr, core_api::get_my_instance(), nullptr);

    // GDI+ 字型表暖機做完要重排：暖機沒做完時 compute_layout() 傳回空矩形。只登記一次
    if (wnd) {
        static const auto registered = [] {
            next_track_toast::when_gdiplus_fonts_ready([] { refresh_layouts(); });
            return true;
        }();
        (void)registered;
    }

    return wnd;
}

void layout(HWND wnd, const RECT& bar_rect)
{
    if (const auto button = Button::from(wnd)) {
        button->set_bar_rect(bar_rect);
        button->apply_layout();
    }
}

HDWP defer_layout(HDWP dwp, HWND wnd, const RECT& bar_rect)
{
    const auto button = Button::from(wnd);
    if (!button)
        return dwp;

    button->set_bar_rect(bar_rect);
    const auto target = button->target_rect();

    if (IsRectEmpty(&target)) {
        if (IsWindowVisible(wnd))
            return DeferWindowPos(dwp, wnd, nullptr, 0, 0, 0, 0,
                SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return dwp;
    }

    // 還藏著的不在批次裡顯示：排版批次之後一定會再呼叫 layout()，由那裡貼好第一格再淡入
    if (!IsWindowVisible(wnd))
        return dwp;

    return DeferWindowPos(dwp, wnd, HWND_TOP, target.left, target.top, target.right - target.left,
        target.bottom - target.top, SWP_NOACTIVATE);
}

} // namespace cui::cover_zoom

// ---- 歌詞防誤拖（2026-11-11）----
// 放在這個檔案是為了共用 main.xml 標記的讀取（歌詞欄位置）與分層視窗的貼圖，免得動到專案檔
namespace cui::lyrics_lock {

namespace {

constexpr wchar_t window_class_name[] = L"columns_ui_lyrics_lock";
namespace overlay = nocturne_eslyric_overlay;

std::vector<HWND>& live_windows()
{
    static std::vector<HWND> windows;
    return windows;
}

// 每個蓋層記著上一次的播放列位置（分割面板座標），設定或模式改了用它重排
std::unordered_map<HWND, RECT>& bar_rects()
{
    static std::unordered_map<HWND, RECT> rects;
    return rects;
}

RECT compute_layout(const RECT& bar_rect)
{
    if (bar_rect.right <= bar_rect.left || !is_enabled())
        return {};

    // 只在展開頁完全展開、而且有歌詞時蓋（歌詞＋VU 表／頻譜時只蓋上半的歌詞，下半是 VU 表／頻譜自己的視窗）
    RECT stage_screen{};
    HWND owner{};
    if (!panels::splitter::FlatSplitterPanel::s_get_now_playing_stage(stage_screen, owner))
        return {};
    const auto mode = main_menu::get_now_playing_mode();
    if (!main_menu::mode_shows_lyrics(mode))
        return {};

    const auto column = cover_zoom::lyrics_column_in_stage(bar_rect.right - bar_rect.left, bar_rect.top);
    if (!column)
        return {};

    auto bottom = column->bottom;
    if (mode != main_menu::NowPlayingMode::lyrics)
        bottom = std::min(bottom, static_cast<LONG>(cover_zoom::lyrics_split_y(bar_rect.top)));
    return RECT{bar_rect.left + column->left, column->top, bar_rect.left + column->right, bottom};
}

void render(HWND wnd)
{
    RECT client{};
    GetClientRect(wnd, &client);
    if (client.right <= 0 || client.bottom <= 0)
        return;

    // 幾乎看不見的底（透明度 1/255）：整塊收得到滑鼠，看起來跟沒蓋一樣
    cover_zoom::present_layered(wnd, client.right, client.bottom, 255, [&](Gdiplus::Graphics& g) {
        const Gdiplus::SolidBrush brush(Gdiplus::Color(1, 0, 0, 0));
        g.FillRectangle(&brush, 0, 0, client.right, client.bottom);
    });
}

void apply_layout(HWND wnd)
{
    const auto it = bar_rects().find(wnd);
    const auto target = it == bar_rects().end() ? RECT{} : compute_layout(it->second);
    overlay::apply_layout(wnd, target, render);
}

LRESULT CALLBACK window_proc(HWND wnd, UINT msg, WPARAM wp, LPARAM lp)
{
    switch (msg) {
    case WM_NCCREATE:
        live_windows().push_back(wnd);
        break;
    case WM_NCDESTROY: {
        auto& windows = live_windows();
        windows.erase(std::remove(windows.begin(), windows.end(), wnd), windows.end());
        bar_rects().erase(wnd);
        break;
    }
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT: {
        PAINTSTRUCT ps{};
        BeginPaint(wnd, &ps);
        EndPaint(wnd, &ps);
        return 0;
    }
    // WM_MOUSEACTIVATE 不攔、交給預設處理（2026-11-12）：這是主視窗裡的子視窗，原本回「不要啟用」，
    // fb2k 在別的程式（例如 LINE）後面時點歌詞區不會跳到前景。預設處理會問上層，主視窗照常被啟用
    case WM_SETCURSOR:
        SetCursor(LoadCursor(nullptr, IDC_ARROW));
        return TRUE;
    // 左鍵（拖曳、點擊、雙擊）全部吃掉：歌詞就拉不動、也不會被點到跳時間
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP:
    case WM_LBUTTONDBLCLK:
    case WM_MOUSEMOVE:
        return 0;
    // 滾輪、右鍵、中鍵照常交給底下的歌詞
    case WM_MOUSEWHEEL:
    case WM_MOUSEHWHEEL:
        return overlay::forward_wheel(wnd, msg, wp, lp);
    case WM_RBUTTONDOWN:
    case WM_RBUTTONUP:
    case WM_RBUTTONDBLCLK:
    case WM_MBUTTONDOWN:
    case WM_MBUTTONUP:
    case WM_MBUTTONDBLCLK:
        overlay::forward_client_message(wnd, msg, wp, lp);
        return 0;
    }
    return DefWindowProc(wnd, msg, wp, lp);
}

} // namespace

bool is_enabled()
{
    return fb2k::configStore::get()->getConfigBool(config_key, enabled_default);
}

void set_enabled(bool enabled)
{
    fb2k::configStore::get()->setConfigBool(config_key, enabled);
    refresh_layouts();
}

HWND create(HWND parent)
{
    static const auto class_registered = [] {
        WNDCLASSEX window_class{};
        window_class.cbSize = sizeof(window_class);
        window_class.style = CS_DBLCLKS;
        window_class.lpfnWndProc = window_proc;
        window_class.hInstance = core_api::get_my_instance();
        window_class.hCursor = LoadCursor(nullptr, IDC_ARROW);
        window_class.lpszClassName = window_class_name;
        return RegisterClassEx(&window_class) != 0;
    }();

    if (!class_registered)
        return nullptr;

    return CreateWindowEx(WS_EX_LAYERED, window_class_name, L"", WS_CHILD | WS_CLIPSIBLINGS, 0, 0, 0, 0, parent,
        nullptr, core_api::get_my_instance(), nullptr);
}

void layout(HWND wnd, const RECT& bar_rect)
{
    bar_rects()[wnd] = bar_rect;
    apply_layout(wnd);
}

HDWP defer_layout(HDWP dwp, HWND wnd, const RECT& bar_rect)
{
    bar_rects()[wnd] = bar_rect;
    const auto target = compute_layout(bar_rect);

    if (IsRectEmpty(&target)) {
        if (IsWindowVisible(wnd))
            return DeferWindowPos(dwp, wnd, nullptr, 0, 0, 0, 0,
                SWP_HIDEWINDOW | SWP_NOMOVE | SWP_NOSIZE | SWP_NOZORDER | SWP_NOACTIVATE);
        return dwp;
    }

    // 還藏著的、或大小要變的不在批次裡處理：排版批次之後一定會再呼叫 layout()，由那裡貼好畫面再顯示
    if (!IsWindowVisible(wnd))
        return dwp;

    return DeferWindowPos(dwp, wnd, HWND_TOP, target.left, target.top, target.right - target.left,
        target.bottom - target.top, SWP_NOACTIVATE);
}

void refresh_layouts()
{
    for (const auto wnd : live_windows())
        apply_layout(wnd);
}

} // namespace cui::lyrics_lock
