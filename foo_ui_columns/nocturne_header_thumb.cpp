#include "pch.h"

#include <charconv>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>

#include "nocturne_header_thumb.h"
#include "wic.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

// 閒置時先做縮圖（2026-12-15，計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭封面縮圖閒置時先做好計畫書.md）。
// 一開始使用者只要 219 和主環境有，2026-12-16 起公開版也帶（計畫書：Nocturne 工作區
// docs\計畫書\公開版與安裝程式\公開版2.1加帶標頭縮圖與WebP背景修正計畫書.md Step 2）。
// 所以編進個人版、開發版 219、公開版；朋友版、169、筆電版不編進去。
// 巨集：NOCTURNE_BUILD_PERSONAL、NOCTURNE_BUILD_219 由 build_columns_ui.ps1 寫進 nocturne_build_info.h，
// NOCTURNE_PUBLIC_BUILD 由 -Public 用 CL 環境變數傳進來
#if defined(NOCTURNE_BUILD_PERSONAL) || defined(NOCTURNE_BUILD_219) || defined(NOCTURNE_PUBLIC_BUILD)
#define NOCTURNE_HEADER_PREBUILD
#endif

// 自編版新增（2026-12-14）：標頭網頁的封面改向這裡要縮好的小圖。
// 計畫書：Nocturne 工作區 docs\計畫書\播放器與介面\標頭封面改向Columns UI要縮好的小圖計畫書.md
//
// 原本標頭（webview\default\index.html 的 resolveArt）向 fb2k 要整張原圖的 base64，fb2k 主執行緒每百萬字卡約 21 ms
// （9.1 MB 的字串 192～253 ms，219 實測），網頁再解碼、縮小、壓 WebP。現在改成這裡在背景執行緒讀圖、縮好，
// 標頭只拿幾十 KB 的小圖：
// - 讀封面照 now_playing_early_cover.cpp：album_art_manager_v2::open 拿正面封面，不用 open_stub（找不到就是找不到）
// - 縮法同標頭的 shrinkArt：短邊縮到指定大小（三檔），比例 0.9 以上就不縮；JPEG 先讓解碼器縮成 1/2、1/4、1/8，
//   再用高品質三次縮放（Step 1 量過 16 張都是最快的縮法），然後照 EXIF 方向轉正、帶色彩設定檔的轉成 sRGB
//   （WebView2 原本會照色彩設定檔顯示，不轉的話顏色會不一樣）
// - 存的格式：縮完還有透明的存 PNG，沒有就存 JPEG 品質 90
// - 背景執行緒最多兩條、優先度調低；新的要求排最前面，排隊中還沒開始的丟掉（連點時只有最後一個是使用者在等的），
//   已經在做的做完照樣記起來
// - 欄位只查記憶體：背景 fresh_ms 內確認過這一首才直接交圖，不然先回「wait」再排背景確認（封面可能剛換過）
// - 縮好的小圖也存在硬碟上（profile\nocturne-header-art，見下面「硬碟快取」），重開 fb2k 後看過的封面不用再解
// - 清單一變就先準備：作用中清單加了歌、換了清單、焦點換了，就把焦點那首排進背景（用最近一次被問的那一檔）；
//   曲目資訊改了，那幾首的確認紀錄丟掉
//
// 背景確認一首的順序（run_job）：
// 1. 列一次音檔所在的資料夾算「資料夾狀態」，跟對照表記的一樣，就直接用記下的原圖指紋，不呼叫 open
//    （fb2k 的 open 會把整張原圖讀進來，冷的 55～163 ms，Step 1 實測）
// 2. 用指紋查記憶體、再查硬碟的縮圖檔，有就交出
// 3. 都沒有才 open 讀原圖、算指紋，再查一次記憶體和硬碟（內嵌封面的音檔改過標籤，封面沒換的話這裡就命中）
// 4. 還是沒有才縮，存進記憶體和硬碟，並記下這次（open 之前列的）資料夾狀態
//
// 閒置時先做（個人版、開發版 219、公開版，見上面 NOCTURNE_HEADER_PREBUILD）：標頭第一次來問之後過一陣子，跟主執行緒拿媒體庫清單，
// 每個資料夾挑路徑排最前面的一首，使用者停下來時一首一首照上面的順序做，縮好的只存硬碟（記憶體那 100 張留給正在看的）。
// 做的時候執行緒進背景模式（CPU 和讀檔的優先度都降到最低）；使用者一有要求就中止正在讀原圖的那首，晚點重做。
// 做過的歌在第一層就結束，所以每次開 fb2k 都整份重排，只有新加的歌、換過的封面真的會讀原圖。
// 有預做的版本第一層也記「沒封面」（2026-12-15）：沒封面的資料夾沒變就不再 open，不然主環境每次開機要多花約 115 秒重找
// 3,370 個沒封面的資料夾（第二次開機 125.5 秒，實測）
// 整份媒體庫那輪做到縮圖總量到修剪後的量（disk_trim_bytes）就停（2026-12-16，計畫書：Nocturne 工作區
// docs\計畫書\公開版與安裝程式\公開版2.1加帶標頭縮圖與WebP背景修正計畫書.md Step 1）：修剪只在存檔之後做，
// 不停的話縮圖加起來超過上限的曲庫每次開機都會做到 500 MB、修剪回 400 MB，下次開機再把剛刪掉的讀原圖做回來。
// 媒體庫新加的資料夾照做：數量跟著真的加了幾張，不會刪了又做

namespace cui::header_thumb {

namespace {

// 格式版本：欄位的回答格式改了，這裡和標頭一起改
constexpr auto format_version = "t1";
// 背景確認過一首之後，欄位多久內直接回答
constexpr ULONGLONG fresh_ms = 2000;
// 記憶體裡記幾張做好的小圖（同標頭的 ART_CACHE_MAX；一張 base64 後約 5～12 萬字）
constexpr size_t memory_max = 100;
// 一首的確認結果超過這麼多筆時，把過期的清掉
constexpr size_t records_prune_at = 256;
// 背景執行緒幾條
constexpr size_t worker_count = 2;
// 超過這麼多像素的圖一次只解一張（6773×4699 那張解開約 127 MB）
constexpr uint64_t big_pixels = 20'000'000;
// 不用縮、又是 JPEG 或 PNG 的原圖，不超過這麼大就原樣交出（EXIF 方向、色彩設定檔留給瀏覽器照舊處理）
constexpr size_t passthrough_max_bytes = 512 * 1024;
// 縮放比例到這裡以上就不縮（同標頭 shrinkArt 的 0.9）
constexpr double no_scale_ratio = 0.9;
constexpr float jpeg_quality = 0.9f;
// ICC 色彩設定檔的色彩空間「RGB 」
constexpr uint32_t icc_rgb_signature = 0x52474220u;

// 硬碟快取：profile 底下的資料夾名、對照表檔名、對照表開頭那行
constexpr auto disk_folder = L"nocturne-header-art";
constexpr auto index_name = L"index.txt";
constexpr auto index_magic = "nocturne-header-art";
constexpr int index_version = 1;
// 縮圖檔加起來超過 500 MB，就把最久沒用到的刪到 400 MB（一張約 23～74 KB，看過 1 萬張約 300～500 MB）
constexpr uint64_t disk_max_bytes = 500ull * 1024 * 1024;
constexpr uint64_t disk_trim_bytes = 400ull * 1024 * 1024;
// 「最後用到」隔這麼久才更新一次，一般命中不弄髒對照表
constexpr int64_t touch_interval_s = 3600;
// 對照表變動停這麼久才寫回硬碟（連點時合併成一次寫）
constexpr ULONGLONG flush_delay_ms = 4000;

#ifdef NOCTURNE_HEADER_PREBUILD
// 閒置時先做：標頭第一次來問之後等多久才去拿媒體庫清單（不跟開機搶）
constexpr ULONGLONG prebuild_start_delay_ms = 30000;
// 媒體庫還沒載完時隔多久再試
constexpr ULONGLONG prebuild_retry_ms = 10000;
// 標頭最後一次來問之後停多久才繼續先做（使用者還在點的時候不做）
constexpr ULONGLONG prebuild_idle_ms = 5000;
// 先做的每一首之間停一下（只有真的讀了原圖的；做過的直接下一首）
constexpr ULONGLONG prebuild_gap_ms = 20;
// 媒體庫新加的資料夾：標頭最後一次來問之後停這麼久就做（使用者一直在點別的資料夾時也輪得到）
constexpr ULONGLONG prebuild_added_idle_ms = 300;
// 新加的待做清單最多排幾個資料夾，超過的照一般的排（一次搬進很多張又同時在點時，背景不要一直讀原圖）
constexpr size_t prebuild_added_max = 30;
#endif

// fb2k 的封面設定（Preferences → Display → Album art；2.x 存在 configStore，任何執行緒都能讀）。
// 正面封面的外部檔名規則用 \r\n 分隔；預設值沒存進設定時讀到空字串（推測預設規則都在音檔同一個資料夾）
constexpr auto front_pattern_key = "albumArt.F1E66F4E-FE09-4B94-91A3-67C23ED1445E.pattern";
constexpr const char* art_int_keys[]{
    "albumArt.preferEmbedded", "albumArt.preferExternal", "albumArt.preferLarger", "albumArt.maxSizeMB"};

// 音檔的副檔名（小寫）。同資料夾的其他音檔不算進資料夾狀態：改別首的標籤不會換掉這首的封面。
// 不在這張表上的一律算進去，寧可多 open 一次，也不要用到舊圖
constexpr std::wstring_view audio_extensions[]{L"flac", L"mp3", L"m4a", L"m4b", L"mp4", L"aac",
    L"ogg", L"oga", L"opus", L"wav", L"w64", L"rf64", L"wv", L"ape", L"dsf", L"dff", L"aif", L"aiff", L"aifc", L"alac",
    L"tak", L"tta", L"wma", L"mpc", L"mp2", L"mka", L"ac3", L"dts"};

// ---- 指紋 ----

constexpr uint64_t fnv_basis = 14695981039346656037ull;

// FNV-1a 64 位元。指紋＝原圖大小（8 bytes little-endian）＋頭、中、尾各 4 KB（不超過 12 KB 就整份），
// 同標頭 artSig 的想法；算法寫在計畫書 Step 4「欄位規格」，標頭要算出一樣的值就照那裡
uint64_t fnv1a(const uint8_t* data, size_t size, uint64_t hash)
{
    for (size_t i = 0; i < size; ++i) {
        hash ^= data[i];
        hash *= 1099511628211ull;
    }
    return hash;
}

template <class Value>
uint64_t fnv1a_value(const Value& value, uint64_t hash)
{
    return fnv1a(reinterpret_cast<const uint8_t*>(&value), sizeof(value), hash);
}

uint64_t sample_fingerprint(const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint8_t length[8]{};
    for (size_t i = 0; i < 8; ++i)
        length[i] = static_cast<uint8_t>(static_cast<uint64_t>(size) >> (8 * i));
    auto hash = fnv1a(length, sizeof(length), fnv_basis);
    constexpr size_t part = 4096;
    if (size <= part * 3)
        return fnv1a(bytes, size, hash);
    hash = fnv1a(bytes, part, hash);
    hash = fnv1a(bytes + size / 2 - part / 2, part, hash);
    return fnv1a(bytes + size - part, part, hash);
}

// ---- 縮圖（只在背景執行緒）----

struct Encoded {
    std::vector<uint8_t> bytes;
    unsigned width{};
    unsigned height{};
    bool png{};
};

std::mutex big_decode_mutex;

bool format_may_have_alpha(IWICImagingFactory* factory, REFWICPixelFormatGUID format)
{
    wil::com_ptr<IWICComponentInfo> info;
    if (FAILED(factory->CreateComponentInfo(format, &info)))
        return false;
    const auto info2 = info.try_query<IWICPixelFormatInfo2>();
    BOOL alpha{};
    return info2 && SUCCEEDED(info2->SupportsTransparency(&alpha)) && alpha;
}

unsigned bits_per_pixel(IWICImagingFactory* factory, REFWICPixelFormatGUID format)
{
    wil::com_ptr<IWICComponentInfo> info;
    THROW_IF_FAILED(factory->CreateComponentInfo(format, &info));
    UINT bpp{};
    THROW_IF_FAILED(info.query<IWICPixelFormatInfo>()->GetBitsPerPixel(&bpp));
    return bpp;
}

wil::com_ptr<IWICBitmapSource> convert(const wil::com_ptr<IWICBitmapSource>& source, REFWICPixelFormatGUID format)
{
    WICPixelFormatGUID current{};
    THROW_IF_FAILED(source->GetPixelFormat(&current));
    if (current == format)
        return source;
    wil::com_ptr<IWICBitmapSource> converted;
    THROW_IF_FAILED(WICConvertBitmapSource(format, source.get(), &converted));
    return converted;
}

// 把整條管線（解碼、縮放、轉換）實際跑完，存成記憶體裡的點陣圖
wil::com_ptr<IWICBitmapSource> materialize(IWICImagingFactory* factory, const wil::com_ptr<IWICBitmapSource>& source)
{
    wil::com_ptr<IWICBitmap> bitmap;
    THROW_IF_FAILED(factory->CreateBitmapFromSource(source.get(), WICBitmapCacheOnLoad, &bitmap));
    return bitmap;
}

// JPEG 先讓解碼器自己縮成 1/2、1/4 或 1/8（挑短邊還不小於 min_short 的最小那個），省掉大半解碼時間。
// 做不到（不是 JPEG、圖不夠大）就傳回原本的 frame
wil::com_ptr<IWICBitmapSource> decoder_downscale(IWICImagingFactory* factory,
    const wil::com_ptr<IWICBitmapFrameDecode>& frame, unsigned width, unsigned height, unsigned min_short)
{
    const auto transform = frame.try_query<IWICBitmapSourceTransform>();
    if (!transform)
        return frame;
    for (const unsigned divisor : {8u, 4u, 2u}) {
        UINT scaled_width = (width + divisor - 1) / divisor;
        UINT scaled_height = (height + divisor - 1) / divisor;
        if (std::min(scaled_width, scaled_height) < min_short)
            continue;
        THROW_IF_FAILED(transform->GetClosestSize(&scaled_width, &scaled_height));
        if (std::min(scaled_width, scaled_height) < min_short || scaled_width >= width)
            continue;
        WICPixelFormatGUID format = GUID_WICPixelFormat24bppBGR;
        THROW_IF_FAILED(transform->GetClosestPixelFormat(&format));
        const auto bpp = bits_per_pixel(factory, format);
        const UINT stride = (scaled_width * bpp + 31) / 32 * 4;
        std::vector<uint8_t> buffer(size_t{stride} * scaled_height);
        THROW_IF_FAILED(transform->CopyPixels(nullptr, scaled_width, scaled_height, &format, WICBitmapTransformRotate0,
            stride, gsl::narrow<UINT>(buffer.size()), buffer.data()));
        wil::com_ptr<IWICBitmap> bitmap;
        THROW_IF_FAILED(factory->CreateBitmapFromMemory(scaled_width, scaled_height, format, stride,
            gsl::narrow<UINT>(buffer.size()), buffer.data(), &bitmap));
        return bitmap;
    }
    return frame;
}

// EXIF 方向 → WIC 的翻轉／旋轉（WIC 先翻再順時針轉；對照 d2d_utils.cpp 的矩陣）
WICBitmapTransformOptions orientation_transform(wic::PhotoOrientation orientation)
{
    using enum wic::PhotoOrientation;
    switch (orientation) {
    case FlipX:
        return WICBitmapTransformFlipHorizontal;
    case Rotate180:
        return WICBitmapTransformRotate180;
    case FlipY:
        return WICBitmapTransformFlipVertical;
    case FlipXAndRotate270:
        return static_cast<WICBitmapTransformOptions>(WICBitmapTransformFlipHorizontal | WICBitmapTransformRotate270);
    case Rotate90:
        return WICBitmapTransformRotate90;
    case FlipXAndRotate90:
        return static_cast<WICBitmapTransformOptions>(WICBitmapTransformFlipHorizontal | WICBitmapTransformRotate90);
    case Rotate270:
        return WICBitmapTransformRotate270;
    default:
        return WICBitmapTransformRotate0;
    }
}

// 原圖帶 RGB 的 ICC 色彩設定檔：轉成 sRGB。轉不了就照原樣（顏色可能跟瀏覽器顯示的略有不同，但不算失敗）。
// CMYK、灰階、會自動轉色彩空間的格式不轉（同 artwork_decoder.cpp 的判斷）；EXIF 色彩空間標記瀏覽器也不看，不轉
wil::com_ptr<IWICBitmapSource> to_srgb(IWICImagingFactory* factory, const wil::com_ptr<IWICBitmapSource>& source,
    const wil::com_ptr<IWICColorContext>& source_context, REFWICPixelFormatGUID format)
{
    if (!source_context)
        return source;
    try {
        WICColorContextType type{};
        THROW_IF_FAILED(source_context->GetType(&type));
        if (type != WICColorContextProfile || wic::get_icc_colour_space_signature(source_context) != icc_rgb_signature)
            return source;
        wil::com_ptr<IWICColorContext> srgb;
        THROW_IF_FAILED(factory->CreateColorContext(&srgb));
        THROW_IF_FAILED(srgb->InitializeFromExifColorSpace(1));
        wil::com_ptr<IWICColorTransform> transform;
        THROW_IF_FAILED(factory->CreateColorTransformer(&transform));
        THROW_IF_FAILED(transform->Initialize(source.get(), source_context.get(), srgb.get(), format));
        return materialize(factory, transform);
    } catch (...) {
        return source;
    }
}

bool has_transparent_pixel(const wil::com_ptr<IWICBitmapSource>& bgra)
{
    UINT width{};
    UINT height{};
    THROW_IF_FAILED(bgra->GetSize(&width, &height));
    const UINT stride = width * 4;
    std::vector<uint8_t> pixels(size_t{stride} * height);
    THROW_IF_FAILED(bgra->CopyPixels(nullptr, stride, gsl::narrow<UINT>(pixels.size()), pixels.data()));
    for (size_t i = 3; i < pixels.size(); i += 4) {
        if (pixels[i] != 255)
            return true;
    }
    return false;
}

std::vector<uint8_t> encode(IWICImagingFactory* factory, const wil::com_ptr<IWICBitmapSource>& source, bool png)
{
    wil::com_ptr<IStream> stream;
    THROW_IF_FAILED(CreateStreamOnHGlobal(nullptr, TRUE, &stream));
    wil::com_ptr<IWICBitmapEncoder> encoder;
    THROW_IF_FAILED(factory->CreateEncoder(png ? GUID_ContainerFormatPng : GUID_ContainerFormatJpeg, nullptr, &encoder));
    THROW_IF_FAILED(encoder->Initialize(stream.get(), WICBitmapEncoderNoCache));
    wil::com_ptr<IWICBitmapFrameEncode> frame;
    wil::com_ptr<IPropertyBag2> properties;
    THROW_IF_FAILED(encoder->CreateNewFrame(&frame, &properties));
    if (!png) {
        PROPBAG2 option{};
        option.pstrName = const_cast<LPOLESTR>(L"ImageQuality");
        VARIANT value{};
        value.vt = VT_R4;
        value.fltVal = jpeg_quality;
        THROW_IF_FAILED(properties->Write(1, &option, &value));
    }
    THROW_IF_FAILED(frame->Initialize(properties.get()));
    UINT width{};
    UINT height{};
    THROW_IF_FAILED(source->GetSize(&width, &height));
    THROW_IF_FAILED(frame->SetSize(width, height));
    WICPixelFormatGUID format = png ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    THROW_IF_FAILED(frame->SetPixelFormat(&format));
    THROW_IF_FAILED(frame->WriteSource(convert(source, format).get(), nullptr));
    THROW_IF_FAILED(frame->Commit());
    THROW_IF_FAILED(encoder->Commit());

    STATSTG stat{};
    THROW_IF_FAILED(stream->Stat(&stat, STATFLAG_NONAME));
    std::vector<uint8_t> bytes(gsl::narrow<size_t>(stat.cbSize.QuadPart));
    const LARGE_INTEGER zero{};
    THROW_IF_FAILED(stream->Seek(zero, STREAM_SEEK_SET, nullptr));
    ULONG read{};
    THROW_IF_FAILED(stream->Read(bytes.data(), gsl::narrow<ULONG>(bytes.size()), &read));
    bytes.resize(read);
    return bytes;
}

// 原圖 → 要交出去的圖（短邊 target）。解不開就丟例外
Encoded make_thumb(IWICImagingFactory* factory, const void* data, size_t size, unsigned target)
{
    wil::com_ptr<IWICImagingFactory> factory_ptr(factory);
    const auto decoder = wic::create_decoder_from_data(data, size, factory_ptr);
    GUID container{};
    THROW_IF_FAILED(decoder->GetContainerFormat(&container));
    const auto is_jpeg = container == GUID_ContainerFormatJpeg;
    const auto is_png = container == GUID_ContainerFormatPng;

    wil::com_ptr<IWICBitmapFrameDecode> frame;
    THROW_IF_FAILED(decoder->GetFrame(0, &frame));
    UINT width{};
    UINT height{};
    THROW_IF_FAILED(frame->GetSize(&width, &height));
    if (!width || !height)
        throw std::runtime_error("empty image");

    const auto orientation = wic::get_photo_orientation(frame).value_or(wic::PhotoOrientation::Original);
    const auto swap_axes = wic::does_orientation_swap_axes(orientation);
    const auto ratio = static_cast<double>(target) / static_cast<double>(std::min(width, height));
    const auto scale = ratio < no_scale_ratio;

    // 不用縮的 JPEG、PNG：原樣交出
    if (!scale && (is_jpeg || is_png) && size <= passthrough_max_bytes) {
        Encoded result;
        const auto* bytes = static_cast<const uint8_t*>(data);
        result.bytes.assign(bytes, bytes + size);
        result.width = swap_axes ? height : width;
        result.height = swap_axes ? width : height;
        result.png = is_png;
        return result;
    }

    WICPixelFormatGUID source_format{};
    THROW_IF_FAILED(frame->GetPixelFormat(&source_format));
    const auto may_have_alpha = format_may_have_alpha(factory, source_format);
    wil::com_ptr<IWICColorContext> colour_context;
    if (!wic::is_auto_colour_space_conversion_pixel_format(source_format)) {
        try {
            colour_context = wic::get_bitmap_source_colour_context(factory_ptr, frame);
        } catch (...) {
        }
    }

    wil::com_ptr<IWICBitmapSource> bitmap;
    {
        // 大圖一次只解一張，兩條背景執行緒同時解兩張大圖會暫時多用上百 MB
        std::unique_lock big_lock(big_decode_mutex, std::defer_lock);
        if (static_cast<uint64_t>(width) * height > big_pixels)
            big_lock.lock();

        wil::com_ptr<IWICBitmapSource> stage = frame;
        if (scale && is_jpeg)
            stage = decoder_downscale(factory, frame, width, height, target);
        // 有透明的用預乘的格式縮（不然半透明的邊會帶出黑邊）
        stage = convert(stage, may_have_alpha ? GUID_WICPixelFormat32bppPBGRA : GUID_WICPixelFormat24bppBGR);
        if (scale) {
            const auto scaled_width = std::max(1u, static_cast<unsigned>(std::lround(width * ratio)));
            const auto scaled_height = std::max(1u, static_cast<unsigned>(std::lround(height * ratio)));
            UINT stage_width{};
            UINT stage_height{};
            THROW_IF_FAILED(stage->GetSize(&stage_width, &stage_height));
            if (stage_width != scaled_width || stage_height != scaled_height)
                stage = wic::resize_bitmap_source(stage, gsl::narrow<int>(scaled_width), gsl::narrow<int>(scaled_height),
                    factory_ptr);
        }
        bitmap = materialize(factory, stage);
    }

    if (orientation != wic::PhotoOrientation::Original) {
        wil::com_ptr<IWICBitmapFlipRotator> rotator;
        THROW_IF_FAILED(factory->CreateBitmapFlipRotator(&rotator));
        THROW_IF_FAILED(rotator->Initialize(bitmap.get(), orientation_transform(orientation)));
        bitmap = materialize(factory, rotator);
    }

    const auto working_format = may_have_alpha ? GUID_WICPixelFormat32bppBGRA : GUID_WICPixelFormat24bppBGR;
    bitmap = materialize(factory, convert(bitmap, working_format));
    bitmap = to_srgb(factory, bitmap, colour_context, working_format);

    Encoded result;
    result.png = may_have_alpha && has_transparent_pixel(bitmap);
    THROW_IF_FAILED(bitmap->GetSize(&result.width, &result.height));
    result.bytes = encode(factory, bitmap, result.png);
    return result;
}

std::string make_answer(uint64_t fingerprint, const Encoded& image)
{
    pfc::string8 base64;
    pfc::base64_encode(base64, image.bytes.data(), image.bytes.size());
    auto text = fmt::format("{}|{:016x}|{}|{}|{}|", format_version, fingerprint, image.width, image.height,
        image.png ? "png" : "jpeg");
    text.append(base64.c_str(), base64.get_length());
    return text;
}

// ---- 檔案 ----

std::wstring widen(const char* text)
{
    return std::wstring(pfc::stringcvt::string_wide_from_utf8(text).get_ptr());
}

// 加上 \\?\，資料夾路徑超過 260 字也列得到
std::wstring long_path(const std::wstring& path)
{
    if (path.starts_with(LR"(\\?\)"))
        return path;
    if (path.starts_with(LR"(\\)"))
        return LR"(\\?\UNC\)" + path.substr(2);
    if (path.size() >= 2 && path[1] == L':')
        return LR"(\\?\)" + path;
    return path;
}

uint64_t filetime_value(const FILETIME& time)
{
    return (static_cast<uint64_t>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
}

int64_t unix_seconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch())
        .count();
}

std::optional<std::string> read_file(const std::wstring& path)
{
    wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL | FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
    if (!file)
        return {};
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(file.get(), &size) || size.QuadPart > 256ll * 1024 * 1024)
        return {};
    std::string data(gsl::narrow<size_t>(size.QuadPart), '\0');
    size_t done{};
    while (done < data.size()) {
        DWORD read{};
        const auto chunk = static_cast<DWORD>(std::min<size_t>(data.size() - done, 1u << 24));
        if (!ReadFile(file.get(), data.data() + done, chunk, &read, nullptr) || !read)
            return {};
        done += read;
    }
    return data;
}

// 先寫「檔名.執行緒.tmp」再改名，fb2k 中途被關掉也不會留下半個檔；兩條背景執行緒寫同一個檔也不會撞名
bool write_file_atomic(const std::wstring& path, const void* data, size_t size)
{
    const auto temp = path + L"." + std::to_wstring(GetCurrentThreadId()) + L".tmp";
    {
        wil::unique_hfile file(
            CreateFileW(temp.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file)
            return false;
        const auto* bytes = static_cast<const uint8_t*>(data);
        size_t done{};
        while (done < size) {
            DWORD written{};
            const auto chunk = static_cast<DWORD>(std::min<size_t>(size - done, 1u << 24));
            if (!WriteFile(file.get(), bytes + done, chunk, &written, nullptr) || !written) {
                file.reset();
                DeleteFileW(temp.c_str());
                return false;
            }
            done += written;
        }
    }
    if (MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING))
        return true;
    DeleteFileW(temp.c_str());
    return false;
}

bool is_audio_name(std::wstring_view name)
{
    const auto dot = name.rfind(L'.');
    if (dot == std::wstring_view::npos || name.size() - dot - 1 > 5)
        return false;
    std::wstring extension(name.substr(dot + 1));
    for (auto& c : extension)
        c = static_cast<wchar_t>(std::towlower(c));
    return std::ranges::find(audio_extensions, extension) != std::end(audio_extensions);
}

// ---- fb2k 的封面設定 ----

struct ArtConfig {
    uint64_t hash{};
    // 檔名規則都在音檔同一個資料夾（規則裡沒有 \ 或 /）：只有這樣，看資料夾才看得出封面換沒換
    bool same_folder{};
};

ArtConfig read_art_config()
{
    ArtConfig config;
    try {
        const auto store = fb2k::configStore::get();
        const auto pattern = store->getConfigString(front_pattern_key, "");
        const std::string_view text = pattern.is_valid() ? pattern->c_str() : "";
        auto hash = fnv1a(reinterpret_cast<const uint8_t*>(text.data()), text.size(), fnv_basis);
        for (const auto* key : art_int_keys)
            hash = fnv1a_value(store->getConfigInt(key, -1), hash);
        config.hash = hash;
        config.same_folder = text.find_first_of("\\/") == std::string_view::npos;
    } catch (...) {
    }
    return config;
}

// 音檔所在資料夾的狀態（第一層）：音檔本身，加上同資料夾裡除了子資料夾、其他音檔之外每個檔的名稱、大小、修改時間，
// 再混進封面設定。改內嵌圖、改標籤會改音檔的大小或時間，加、刪、換封面檔會改檔案清單，所以 fb2k 會挑哪張圖，
// 這個值都跟著變。列一次資料夾就拿得到（Step 1 實測 0.01～0.10 ms），不對音檔個別取屬性（冷的 12～17 ms）。
// 音檔本身不是認得的音檔（.cue 這類，封面可能在別的檔裡）就把同資料夾每個檔都算進去。
// 不是本機檔案（壓縮檔裡的歌、網路串流）、列不出來、音檔不在清單上，就是 nullopt（不走第一層）
std::optional<uint64_t> folder_state(const char* path, uint64_t config)
{
    if (_strnicmp(path, "file://", 7) != 0)
        return {};
    const auto native = widen(path + 7);
    const auto slash = native.find_last_of(L"\\/");
    if (slash == std::wstring::npos || slash + 1 >= native.size())
        return {};
    const auto own_name = native.substr(slash + 1);
    const auto skip_audio = is_audio_name(own_name);

    WIN32_FIND_DATAW data{};
    const auto pattern = long_path(native.substr(0, slash)) + L"\\*";
    wil::unique_hfind find(FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH));
    if (!find)
        return {};

    // 每個檔各算一個雜湊再相加，跟列出來的順序無關
    uint64_t sum{};
    uint64_t count{};
    bool own_found{};
    do {
        if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
            continue;
        const auto own = CompareStringOrdinal(data.cFileName, -1, own_name.c_str(), -1, TRUE) == CSTR_EQUAL;
        if (own)
            own_found = true;
        else if (skip_audio && is_audio_name(data.cFileName))
            continue;
        auto hash = fnv1a(reinterpret_cast<const uint8_t*>(data.cFileName), wcslen(data.cFileName) * sizeof(wchar_t),
            fnv_basis);
        hash = fnv1a_value(data.nFileSizeHigh, hash);
        hash = fnv1a_value(data.nFileSizeLow, hash);
        hash = fnv1a_value(filetime_value(data.ftLastWriteTime), hash);
        sum += hash;
        ++count;
    } while (FindNextFileW(find.get(), &data));

    if (!own_found)
        return {};
    auto hash = fnv1a_value(config, fnv_basis);
    hash = fnv1a_value(sum, hash);
    return fnv1a_value(count, hash);
}

// ---- 硬碟快取（只在背景執行緒和 on_quit 碰；受 disk_mutex 保護）----
//
// profile\nocturne-header-art 底下：
// - 縮圖檔「指紋16位_短邊.jpg|png」（例如 0123456789abcdef_400.jpg）
// - 對照表 index.txt，第一行「nocturne-header-art、格式版本、封面設定的雜湊」，之後幾種行，欄位用 tab 隔開：
//   「T 資料夾狀態 指紋 音檔」：第一層，音檔是「路徑|子曲目」，放在最後（只記 file:// 的路徑，Windows 檔名沒有 tab）
//   「F 指紋 檔 是否PNG 位元組 寬 高 最後用到」：第二層。記寬高，命中時不用再讀圖頭
//   「N 資料夾狀態 音檔」：第一層的「沒封面」（只有閒置時先做的版本會寫、會讀；其他版本和舊版讀到不認得的行就略過）
//   封面設定的雜湊對不上（改過封面設定）就丟掉所有 T、N 行；F 行照指紋找，照樣能用
// - 對照表在背景讀進記憶體；變動停 flush_delay_ms 之後合併成一次寫，關 fb2k 時再寫一次
// - 縮圖檔超過 disk_max_bytes 就把最久沒用到的刪到 disk_trim_bytes；「用到」記在對照表裡，不改檔案時間
// - 載入後閒下來時，把不在表上的縮圖檔、留下來的 .tmp 刪掉（只刪這次開 fb2k 之前的檔，正在寫的不會被刪）
// - 沒封面：閒置時先做的版本記成 N 行，資料夾狀態沒變就不再 open（2026-12-15，計畫書 Step 8；原本照 11/18 的設計每次重找，
//   那時記封面的是標頭網頁、看不出補了封面。加封面檔、嵌進第一首、改標籤、改封面設定都會改到資料夾狀態，照樣會重找）。
//   N 行沒有縮圖可以修剪，整份媒體庫那輪先做完時，把這次開 fb2k 一直沒碰過的丟掉（資料夾搬走、刪掉了）
// - 解不開的不記（重開 fb2k 前記在 bad_images）；其他版本沒封面也不記，每次重找
// - 怎麼清：fb2k 關著時刪掉整個資料夾，下次開會重建

struct FolderMatch {
    uint64_t state{};
    uint64_t fingerprint{};
    // 沒封面（N 行）：fb2k 照封面設定找不到，fingerprint 不用。只有閒置時先做的版本會設
    bool no_art{};
    // 這次開 fb2k 之後第一層對上過、或剛記的（只在記憶體）：整份媒體庫那輪先做完時，沒碰過的 N 行丟掉
    bool touched{};
};

struct DiskThumb {
    uint64_t bytes{};
    unsigned width{};
    unsigned height{};
    bool png{};
    int64_t last_used{};
    // 從對照表讀進來、還沒確認檔案在不在
    bool unverified{};
};

using DiskKey = std::pair<uint64_t, size_t>;

// 欄位、排工作、背景執行緒共用的鎖和叫醒用的條件變數（受它保護的東西在下面「共用狀態」）。
// 硬碟快取用自己的 disk_mutex；兩把鎖不會同時拿
std::mutex state_mutex;
std::condition_variable wake;

struct Disk {
    bool loaded{};
    bool usable{};
    std::wstring dir;
    uint64_t config{};
    // 開始載入的時間（FILETIME）：比這早的 .tmp、不在表上的檔才刪
    uint64_t session_start{};
    std::unordered_map<std::string, FolderMatch> folders;
    std::map<DiskKey, DiskThumb> thumbs;
    uint64_t total{};
};

std::mutex disk_mutex;
Disk disk;
// 對照表最後一次變動的時間（GetTickCount64），0＝跟硬碟上的一樣
std::atomic<ULONGLONG> index_dirty_at{};
// 載入完、等閒下來時整理一次快取資料夾
std::atomic<bool> maintenance_wanted{};

std::wstring thumb_file_name(uint64_t fingerprint, size_t tier, bool png)
{
    wchar_t name[48]{};
    swprintf_s(name, L"%016llx_%u.%ls", static_cast<unsigned long long>(fingerprint), tier_sizes[tier],
        png ? L"png" : L"jpg");
    return name;
}

std::vector<std::string_view> split_tabs(std::string_view line)
{
    std::vector<std::string_view> fields;
    for (;;) {
        const auto tab = line.find('\t');
        fields.push_back(line.substr(0, tab));
        if (tab == std::string_view::npos)
            return fields;
        line.remove_prefix(tab + 1);
    }
}

template <class Value>
bool parse_number(std::string_view text, Value& value, int base = 10)
{
    const auto [end, error] = std::from_chars(text.data(), text.data() + text.size(), value, base);
    return error == std::errc{} && end == text.data() + text.size() && !text.empty();
}

void parse_index_locked(std::string_view text, uint64_t config)
{
    bool header = true;
    bool keep_folders = false;
    while (!text.empty()) {
        const auto end = text.find('\n');
        auto line = text.substr(0, end);
        text = end == std::string_view::npos ? std::string_view{} : text.substr(end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);
        const auto fields = split_tabs(line);

        if (header) {
            header = false;
            int version{};
            uint64_t saved_config{};
            // 不認得的格式：整份不用，縮圖檔等整理時當成不在表上的刪掉
            if (fields.size() != 3 || fields[0] != index_magic || !parse_number(fields[1], version)
                || version != index_version || !parse_number(fields[2], saved_config, 16))
                return;
            keep_folders = saved_config == config;
            continue;
        }

        if (fields.size() == 4 && fields[0] == "T") {
            FolderMatch match;
            if (keep_folders && parse_number(fields[1], match.state, 16)
                && parse_number(fields[2], match.fingerprint, 16) && !fields[3].empty())
                disk.folders[std::string(fields[3])] = match;
#ifdef NOCTURNE_HEADER_PREBUILD
        } else if (fields.size() == 3 && fields[0] == "N") {
            FolderMatch match;
            match.no_art = true;
            if (keep_folders && parse_number(fields[1], match.state, 16) && !fields[2].empty())
                disk.folders[std::string(fields[2])] = match;
#endif
        } else if (fields.size() == 8 && fields[0] == "F") {
            uint64_t fingerprint{};
            size_t tier{};
            int png{};
            DiskThumb thumb;
            if (parse_number(fields[1], fingerprint, 16) && parse_number(fields[2], tier) && tier < tier_sizes.size()
                && parse_number(fields[3], png) && parse_number(fields[4], thumb.bytes)
                && parse_number(fields[5], thumb.width) && parse_number(fields[6], thumb.height)
                && parse_number(fields[7], thumb.last_used)) {
                thumb.png = png != 0;
                thumb.unverified = true;
                auto& slot = disk.thumbs[{fingerprint, tier}];
                disk.total -= std::min(disk.total, slot.bytes);
                slot = thumb;
                disk.total += thumb.bytes;
            }
        }
    }
}

std::string serialize_index_locked()
{
    std::string text = fmt::format("{}\t{}\t{:016x}\n", index_magic, index_version, disk.config);
    text.reserve(text.size() + disk.thumbs.size() * 64 + disk.folders.size() * 160);
    for (const auto& [key, thumb] : disk.thumbs)
        fmt::format_to(std::back_inserter(text), "F\t{:016x}\t{}\t{}\t{}\t{}\t{}\t{}\n", key.first, key.second,
            thumb.png ? 1 : 0, thumb.bytes, thumb.width, thumb.height, thumb.last_used);
    for (const auto& [track, match] : disk.folders) {
        if (match.no_art)
            fmt::format_to(std::back_inserter(text), "N\t{:016x}\t{}\n", match.state, track);
        else
            fmt::format_to(
                std::back_inserter(text), "T\t{:016x}\t{:016x}\t{}\n", match.state, match.fingerprint, track);
    }
    return text;
}

// 標成要存檔。從乾淨變髒時叫醒第一條背景執行緒排存檔的時間
// （先拿一下 state_mutex 再叫，背景執行緒不會在「看過沒髒、還沒開始等」的空檔漏掉這次）
void mark_index_dirty()
{
    if (index_dirty_at.exchange(GetTickCount64()) == 0) {
        { std::scoped_lock lock(state_mutex); }
        wake.notify_all();
    }
}

// T 行指的指紋一張縮圖都沒有了，留著也省不了 open，丟掉（N 行沒有縮圖，不在這裡丟）
void prune_folders_locked()
{
    std::unordered_set<uint64_t> fingerprints;
    for (const auto& item : disk.thumbs)
        fingerprints.insert(item.first.first);
    std::erase_if(disk.folders,
        [&](const auto& item) { return !item.second.no_art && !fingerprints.contains(item.second.fingerprint); });
}

// 超過上限：最久沒用到的先從表上拿掉，傳回要刪的檔名（出了鎖再刪）
std::vector<std::wstring> trim_locked()
{
    std::vector<std::wstring> remove;
    if (disk.total <= disk_max_bytes)
        return remove;
    std::vector<std::map<DiskKey, DiskThumb>::iterator> order;
    order.reserve(disk.thumbs.size());
    for (auto it = disk.thumbs.begin(); it != disk.thumbs.end(); ++it)
        order.push_back(it);
    std::ranges::sort(order, {}, [](const auto& it) { return it->second.last_used; });
    for (const auto& it : order) {
        if (disk.total <= disk_trim_bytes)
            break;
        remove.push_back(thumb_file_name(it->first.first, it->first.second, it->second.png));
        disk.total -= std::min(disk.total, it->second.bytes);
        disk.thumbs.erase(it);
    }
    prune_folders_locked();
    return remove;
}

void delete_files(const std::wstring& dir, const std::vector<std::wstring>& names)
{
    for (const auto& name : names) {
        if (core_api::is_shutting_down())
            return;
        DeleteFileW((dir + L"\\" + name).c_str());
    }
}

// 第一次有工作時在背景載入對照表（兩條背景執行緒都會叫，後到的等先到的載完）
void load_disk()
{
    {
        std::scoped_lock lock(disk_mutex);
        if (disk.loaded)
            return;
        disk.loaded = true;
        FILETIME now{};
        GetSystemTimeAsFileTime(&now);
        disk.session_start = filetime_value(now);
        try {
            const pfc::string8 profile = ::filesystem::g_get_native_path(core_api::get_profile_path());
            disk.dir = long_path(widen(profile.c_str()) + L"\\" + disk_folder);
        } catch (...) {
            return;
        }
        if (!CreateDirectoryW(disk.dir.c_str(), nullptr) && GetLastError() != ERROR_ALREADY_EXISTS)
            return;
        disk.usable = true;
        disk.config = read_art_config().hash;
        if (const auto text = read_file(disk.dir + L"\\" + index_name))
            parse_index_locked(*text, disk.config);
    }
    maintenance_wanted = true;
    { std::scoped_lock lock(state_mutex); }
    wake.notify_all();
}

void flush_index()
{
    std::string text;
    std::wstring path;
    {
        std::scoped_lock lock(disk_mutex);
        index_dirty_at = 0;
        if (!disk.usable)
            return;
        text = serialize_index_locked();
        path = disk.dir + L"\\" + index_name;
    }
    // 寫不進去（硬碟滿了之類）不重試，下次有變動再寫
    write_file_atomic(path, text.data(), text.size());
}

// 載入後整理一次：表上有、檔案不見的拿掉；不在表上的縮圖檔、留下來的 .tmp 刪掉；超過上限就修剪
void maintain_disk()
{
    std::wstring dir;
    uint64_t session_start{};
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return;
        dir = disk.dir;
        session_start = disk.session_start;
    }

    std::unordered_map<std::wstring, uint64_t> on_disk;
    WIN32_FIND_DATAW data{};
    wil::unique_hfind find(FindFirstFileExW((dir + L"\\*").c_str(), FindExInfoBasic, &data, FindExSearchNameMatch,
        nullptr, FIND_FIRST_EX_LARGE_FETCH));
    if (!find)
        return;
    do {
        if (!(data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY))
            on_disk.emplace(data.cFileName, filetime_value(data.ftLastWriteTime));
    } while (FindNextFileW(find.get(), &data) && !core_api::is_shutting_down());
    find.reset();

    std::vector<std::wstring> remove;
    bool changed{};
    {
        std::scoped_lock lock(disk_mutex);
        std::unordered_set<std::wstring> known;
        for (auto it = disk.thumbs.begin(); it != disk.thumbs.end();) {
            auto name = thumb_file_name(it->first.first, it->first.second, it->second.png);
            if (it->second.unverified && !on_disk.contains(name)) {
                disk.total -= std::min(disk.total, it->second.bytes);
                it = disk.thumbs.erase(it);
                changed = true;
                continue;
            }
            it->second.unverified = false;
            known.insert(std::move(name));
            ++it;
        }
        for (const auto& [name, written] : on_disk) {
            // 這次開 fb2k 之後才寫的（正在寫的 .tmp、剛存的縮圖）不碰
            if (written >= session_start || name == index_name || known.contains(name))
                continue;
            remove.push_back(name);
        }
        auto trimmed = trim_locked();
        if (!trimmed.empty())
            changed = true;
        remove.insert(remove.end(), std::make_move_iterator(trimmed.begin()), std::make_move_iterator(trimmed.end()));
        if (changed)
            prune_folders_locked();
    }
    delete_files(dir, remove);
    if (changed)
        mark_index_dirty();
}

// 封面設定在 fb2k 開著時改了：舊設定記的 T 行都用不到了
void note_config(uint64_t config)
{
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable || disk.config == config)
            return;
        disk.config = config;
        disk.folders.clear();
    }
    mark_index_dirty();
}

// 第一層：這首記的資料夾狀態跟現在一樣，傳回記下的那筆（有封面的指紋，或「沒封面」）
std::optional<FolderMatch> match_folder(const std::string& track, uint64_t state)
{
    std::scoped_lock lock(disk_mutex);
    const auto it = disk.folders.find(track);
    if (it == disk.folders.end() || it->second.state != state)
        return {};
    it->second.touched = true;
    return it->second;
}

void remember_folder(const std::string& track, uint64_t state, uint64_t fingerprint)
{
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return;
        auto& match = disk.folders[track];
        if (!match.no_art && match.state == state && match.fingerprint == fingerprint)
            return;
        match = FolderMatch{state, fingerprint};
    }
    mark_index_dirty();
}

#ifdef NOCTURNE_HEADER_PREBUILD
// 沒封面也記下這次的資料夾狀態（N 行）：狀態沒變就不再 open（計畫書 Step 8）
void remember_no_art(const std::string& track, uint64_t state)
{
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return;
        auto& match = disk.folders[track];
        match.touched = true;
        if (match.no_art && match.state == state)
            return;
        match = FolderMatch{state, 0, true, true};
    }
    mark_index_dirty();
}

// 整份媒體庫那輪先做完：這次開 fb2k 一直沒碰過的 N 行丟掉（資料夾搬走、刪掉了，留著只會越積越多）。傳回丟了幾行
size_t drop_untouched_no_art()
{
    size_t dropped{};
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return 0;
        dropped = std::erase_if(disk.folders, [](const auto& item) { return item.second.no_art && !item.second.touched; });
    }
    if (dropped)
        mark_index_dirty();
    return dropped;
}

// 縮圖總量到修剪後的量了沒：整份媒體庫那輪先做到這裡就停（見檔頭「閒置時先做」）
bool disk_reached_trim()
{
    std::scoped_lock lock(disk_mutex);
    return disk.usable && disk.total >= disk_trim_bytes;
}
#endif

void touch_disk_thumb(uint64_t fingerprint, size_t tier)
{
    const auto now = unix_seconds();
    {
        std::scoped_lock lock(disk_mutex);
        const auto it = disk.thumbs.find({fingerprint, tier});
        if (it == disk.thumbs.end() || now - it->second.last_used < touch_interval_s)
            return;
        it->second.last_used = now;
    }
    mark_index_dirty();
}

std::optional<Encoded> read_disk_thumb(uint64_t fingerprint, size_t tier)
{
    std::wstring path;
    DiskThumb thumb;
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return {};
        const auto it = disk.thumbs.find({fingerprint, tier});
        if (it == disk.thumbs.end())
            return {};
        thumb = it->second;
        path = disk.dir + L"\\" + thumb_file_name(fingerprint, tier, thumb.png);
    }

    const auto data = read_file(path);
    if (!data || data->size() != thumb.bytes) {
        // 檔案被刪掉或改過：從表上拿掉，這次照讀原圖重縮
        {
            std::scoped_lock lock(disk_mutex);
            const auto it = disk.thumbs.find({fingerprint, tier});
            if (it == disk.thumbs.end() || it->second.bytes != thumb.bytes || it->second.png != thumb.png)
                return {};
            disk.total -= std::min(disk.total, it->second.bytes);
            disk.thumbs.erase(it);
        }
        mark_index_dirty();
        return {};
    }

    touch_disk_thumb(fingerprint, tier);
    Encoded image;
    image.bytes.assign(data->begin(), data->end());
    image.width = thumb.width;
    image.height = thumb.height;
    image.png = thumb.png;
    return image;
}

void store_disk_thumb(uint64_t fingerprint, size_t tier, const Encoded& image)
{
    std::wstring dir;
    {
        std::scoped_lock lock(disk_mutex);
        if (!disk.usable)
            return;
        dir = disk.dir;
    }
    if (!write_file_atomic(dir + L"\\" + thumb_file_name(fingerprint, tier, image.png), image.bytes.data(),
            image.bytes.size()))
        return;

    std::vector<std::wstring> remove;
    {
        std::scoped_lock lock(disk_mutex);
        auto& slot = disk.thumbs[{fingerprint, tier}];
        disk.total -= std::min(disk.total, slot.bytes);
        slot = DiskThumb{image.bytes.size(), image.width, image.height, image.png, unix_seconds(), false};
        disk.total += slot.bytes;
        remove = trim_locked();
    }
    delete_files(dir, remove);
    mark_index_dirty();
}

// ---- 共用狀態（受 state_mutex 保護；欄位可能在任何執行緒被讀）----

enum class Kind { art, none, error };

// 背景對一首歌確認過的結果
struct Record {
    Kind kind{};
    uint64_t fingerprint{};
    ULONGLONG confirmed{};
};

struct Thumb {
    uint64_t fingerprint{};
    size_t tier{};
    std::shared_ptr<const std::string> answer;
};

struct Job {
    metadb_handle_ptr track;
    std::string key;
    size_t tier{};
    // 閒置時先做的（不是標頭正在等的）：只存硬碟，不進記憶體、不記確認紀錄
    bool prebuild{};
    // 閒置時先做、從新加的待做清單拿的（被中止時放回那條；縮圖總量到上限時照做）
    bool added{};
};

// run_job 的結果（閒置時先做的統計用）。known_none：第一層對上記下的「沒封面」，沒 open（只有閒置時先做的版本）；
// limit：縮圖總量到上限，整份媒體庫那輪剩下的不做（沒有 run_job，只在閒置時先做的版本）
enum class Outcome { cached, made, none, known_none, error, aborted, limit };

// 背景執行緒這一輪要做什麼
enum class WorkerTask { job, flush, maintain, group, prebuild };

std::deque<Job> queue;
// 正在做的（key, tier）
std::vector<std::pair<std::string, size_t>> running;
std::unordered_map<std::string, Record> records;
// 最近用到的在最前面
std::list<Thumb> thumbs;
// 解不開的原圖（指紋）：重開 fb2k 前不再解
std::unordered_set<uint64_t> bad_images;
bool stopping{};
std::vector<std::thread> workers;
std::array<std::unique_ptr<abort_callback_impl>, worker_count> aborts;

// 最近一次被問的檔（-1＝還沒被問過，清單變了也不先準備）。任何執行緒都可能寫
std::atomic<int> last_tier{-1};
// 已經排了一個「先準備」到主執行緒、還沒輪到
std::atomic<bool> prefetch_queued{};

#ifdef NOCTURNE_HEADER_PREBUILD
// ---- 閒置時先做（受 state_mutex 保護）----
// 等著先做的歌（每個資料夾一首，照路徑排）
std::deque<metadb_handle_ptr> prebuild_items;
// 媒體庫新加的資料夾：比 prebuild_items 先做，停手 prebuild_added_idle_ms 就做
std::deque<metadb_handle_ptr> prebuild_added_items;
// 從主執行緒拿到、還沒分組的歌。added：媒體庫通知來的（fb2k 開著時新加的），不是整份媒體庫
struct PrebuildList {
    std::shared_ptr<metadb_handle_list> items;
    bool added{};
};
std::deque<PrebuildList> prebuild_lists;
// 什麼時候去拿媒體庫清單（0＝還沒排；標頭第一次來問時排）
ULONGLONG prebuild_list_due{};
// 已經請主執行緒去拿了（拿到之後也一直是 true，之後的新歌走媒體庫通知）
bool prebuild_list_requested{};
// 整份媒體庫拿到了：之後媒體庫通知的新歌才收（之前的都在整份裡）
bool prebuild_library_seen{};
// 有一條背景執行緒正在分組或先做（一次只做一件）
bool prebuild_busy{};
// 正在先做一首（中止旗標只對這個有意義）
bool prebuild_job_running{};
// 標頭最後一次來問的時間；先做的下一首最早什麼時候開始
ULONGLONG last_demand{};
ULONGLONG prebuild_next_at{};
// 先做用的中止旗標：使用者有要求時舉起，讓正在讀原圖的那首停下來（第一次有工作時建，跟 aborts 一起）
std::unique_ptr<abort_callback_impl> prebuild_abort;

// 這一輪的統計，做完印到 Console
struct PrebuildStats {
    size_t library{};
    size_t folders{};
    size_t made{};
    size_t cached{};
    size_t none{};
    size_t known_none{};
    size_t error{};
    size_t aborted{};
    // 縮圖總量到上限，整份媒體庫那輪沒做的資料夾數
    size_t limit_skipped{};
    ULONGLONG started{};
};
PrebuildStats prebuild_stats;
#endif

std::string make_key(const metadb_handle_ptr& track)
{
    std::string key = track->get_path();
    key += '|';
    key += std::to_string(track->get_subsong_index());
    return key;
}

std::shared_ptr<const std::string> find_thumb_locked(uint64_t fingerprint, size_t tier)
{
    for (auto it = thumbs.begin(); it != thumbs.end(); ++it) {
        if (it->fingerprint == fingerprint && it->tier == tier) {
            thumbs.splice(thumbs.begin(), thumbs, it);
            return thumbs.front().answer;
        }
    }
    return {};
}

void add_thumb_locked(uint64_t fingerprint, size_t tier, std::shared_ptr<const std::string> answer)
{
    if (find_thumb_locked(fingerprint, tier))
        return;
    thumbs.push_front(Thumb{fingerprint, tier, std::move(answer)});
    while (thumbs.size() > memory_max)
        thumbs.pop_back();
}

void record_locked(const std::string& key, Kind kind, uint64_t fingerprint)
{
    const auto now = GetTickCount64();
    records[key] = Record{kind, fingerprint, now};
    if (records.size() > records_prune_at)
        std::erase_if(records, [now](const auto& item) { return now - item.second.confirmed > fresh_ms; });
}

// ---- 背景執行緒 ----

// 記憶體或硬碟已經有這張原圖這一檔的縮圖：記成確認過，傳回 true
bool finish_from_cache(const Job& job, uint64_t fingerprint)
{
    // 閒置時先做的：硬碟上有就好，不讀進記憶體（記憶體那 100 張留給使用者正在看的），也不算「用到」
    if (job.prebuild) {
        std::scoped_lock lock(disk_mutex);
        return disk.usable && disk.thumbs.contains({fingerprint, job.tier});
    }

    bool in_memory{};
    {
        std::scoped_lock lock(state_mutex);
        if (find_thumb_locked(fingerprint, job.tier)) {
            record_locked(job.key, Kind::art, fingerprint);
            in_memory = true;
        }
    }
    if (in_memory) {
        touch_disk_thumb(fingerprint, job.tier);
        return true;
    }

    const auto image = read_disk_thumb(fingerprint, job.tier);
    if (!image)
        return false;
    auto answer = std::make_shared<const std::string>(make_answer(fingerprint, *image));
    std::scoped_lock lock(state_mutex);
    add_thumb_locked(fingerprint, job.tier, std::move(answer));
    record_locked(job.key, Kind::art, fingerprint);
    return true;
}

Outcome run_job(const Job& job, IWICImagingFactory* factory, abort_callback& abort)
{
    // 確認紀錄只給標頭正在等的；閒置時先做的不記（不然一直把使用者剛點的擠掉）
    const auto record = [&job](Kind kind, uint64_t fingerprint) {
        if (job.prebuild)
            return;
        std::scoped_lock lock(state_mutex);
        record_locked(job.key, kind, fingerprint);
    };

    // 第一層：資料夾跟上次 open 之前一樣，就用記下的指紋，不 open
    const auto config = read_art_config();
    note_config(config.hash);
    std::optional<uint64_t> state;
    if (config.same_folder)
        state = folder_state(job.track->get_path(), config.hash);
    if (state) {
        if (const auto match = match_folder(job.key, *state)) {
#ifdef NOCTURNE_HEADER_PREBUILD
            // 上次 open 時沒封面、資料夾之後沒變：照樣沒封面，不 open
            if (match->no_art) {
                record(Kind::none, 0);
                return Outcome::known_none;
            }
#endif
            if (finish_from_cache(job, match->fingerprint))
                return Outcome::cached;
        }
    }

    album_art_data_ptr data;
    try {
        const pfc::list_single_ref_t<metadb_handle_ptr> items(job.track);
        const pfc::list_single_ref_t<GUID> ids(album_art_ids::cover_front);
        const auto instance = album_art_manager_v2::get()->open(items, ids, abort);
        if (!instance->query(album_art_ids::cover_front, data, abort))
            data.release();
    } catch (const exception_aborted&) {
        return Outcome::aborted;
    } catch (const exception_album_art_not_found&) {
        data.release();
    } catch (...) {
        record(Kind::error, 0);
        return Outcome::error;
    }

    if (!data.is_valid() || data->get_size() == 0) {
        record(Kind::none, 0);
#ifdef NOCTURNE_HEADER_PREBUILD
        if (state)
            remember_no_art(job.key, *state);
#endif
        return Outcome::none;
    }

    const auto fingerprint = sample_fingerprint(data->get_ptr(), data->get_size());
    {
        std::scoped_lock lock(state_mutex);
        if (bad_images.contains(fingerprint)) {
            if (!job.prebuild)
                record_locked(job.key, Kind::error, fingerprint);
            return Outcome::error;
        }
    }

    // 第二層：原圖沒換（例如內嵌封面的音檔只改了標籤），記憶體或硬碟照樣有
    if (finish_from_cache(job, fingerprint)) {
        if (state)
            remember_folder(job.key, *state, fingerprint);
        return Outcome::cached;
    }

    std::optional<Encoded> image;
    try {
        image = make_thumb(factory, data->get_ptr(), data->get_size(), tier_sizes[job.tier]);
    } catch (...) {
    }

    if (!image) {
        std::scoped_lock lock(state_mutex);
        bad_images.insert(fingerprint);
        if (!job.prebuild)
            record_locked(job.key, Kind::error, fingerprint);
        return Outcome::error;
    }

    // 先交給欄位，再存硬碟（閒置時先做的只存硬碟）
    if (!job.prebuild) {
        auto answer = std::make_shared<const std::string>(make_answer(fingerprint, *image));
        std::scoped_lock lock(state_mutex);
        add_thumb_locked(fingerprint, job.tier, std::move(answer));
        record_locked(job.key, Kind::art, fingerprint);
    }
    store_disk_thumb(fingerprint, job.tier, *image);
    if (state)
        remember_folder(job.key, *state, fingerprint);
    return Outcome::made;
}

#ifdef NOCTURNE_HEADER_PREBUILD
// ---- 閒置時先做 ----

// 標頭來問、或清單一變要先準備：記下時間（一般的停 prebuild_idle_ms、新加的停 prebuild_added_idle_ms
// 才繼續先做），正在讀原圖的那首中止
void note_demand_locked()
{
    last_demand = GetTickCount64();
    if (prebuild_job_running && prebuild_abort)
        prebuild_abort->abort();
}

// 主執行緒：拿整份媒體庫交給背景分組（媒體庫清單只能在主執行緒拿）。還沒載完就晚點再試
void collect_library()
{
    if (core_api::is_shutting_down())
        return;
    const auto api = library_manager_v4::get();
    {
        std::scoped_lock lock(state_mutex);
        if (stopping)
            return;
        if (!api->is_initialized()) {
            prebuild_list_requested = false;
            prebuild_list_due = GetTickCount64() + prebuild_retry_ms;
        } else {
            auto items = std::make_shared<metadb_handle_list>();
            api->get_all_items(*items);
            prebuild_library_seen = true;
            prebuild_stats.library += items->get_count();
            prebuild_lists.push_back(PrebuildList{std::move(items), false});
        }
    }
    wake.notify_all();
}

// 背景：每個資料夾挑路徑排最前面的一首（同一個檔取子曲目最小的），再照路徑排。只收本機檔案
std::deque<metadb_handle_ptr> group_by_folder(const metadb_handle_list& items)
{
    struct Pick {
        std::string path;
        metadb_handle_ptr track;
    };
    std::unordered_map<std::string, Pick> folders;
    const auto count = items.get_count();
    for (size_t index = 0; index < count; ++index) {
        if (index % 4096 == 0 && core_api::is_shutting_down())
            return {};
        const auto& track = items[index];
        const char* path = track->get_path();
        if (_strnicmp(path, "file://", 7) != 0)
            continue;
        const std::string_view view(path);
        const auto slash = view.find_last_of("\\/");
        if (slash == std::string_view::npos)
            continue;
        auto [it, inserted] = folders.try_emplace(std::string(view.substr(0, slash)), Pick{path, track});
        if (inserted)
            continue;
        const auto order = metadb::path_compare(path, it->second.path.c_str());
        if (order < 0 || (order == 0 && track->get_subsong_index() < it->second.track->get_subsong_index()))
            it->second = Pick{path, track};
    }

    std::vector<Pick> picks;
    picks.reserve(folders.size());
    for (auto& item : folders)
        picks.push_back(std::move(item.second));
    std::ranges::sort(
        picks, [](const Pick& a, const Pick& b) { return metadb::path_compare(a.path.c_str(), b.path.c_str()) < 0; });

    std::deque<metadb_handle_ptr> result;
    for (auto& pick : picks)
        result.push_back(std::move(pick.track));
    return result;
}

// 背景執行緒閒著時（拿著 state_mutex）：看要不要去拿媒體庫、分組、先做下一首。
// 要做事就填好 task／job／list 傳回 true；要等的話把最早該醒來的時間放進 wake_at
bool prebuild_step_locked(
    ULONGLONG now, WorkerTask& task, Job& job, PrebuildList& list, std::optional<ULONGLONG>& wake_at)
{
    const auto wake_by = [&wake_at](ULONGLONG at) { wake_at = wake_at ? std::min(*wake_at, at) : at; };

    if (!prebuild_list_requested && prebuild_list_due) {
        if (now >= prebuild_list_due) {
            prebuild_list_requested = true;
            fb2k::inMainThread([] { collect_library(); });
        } else {
            wake_by(prebuild_list_due);
        }
    }
    if (prebuild_busy)
        return false;

    if (!prebuild_lists.empty()) {
        list = std::move(prebuild_lists.front());
        prebuild_lists.pop_front();
        prebuild_busy = true;
        task = WorkerTask::group;
        return true;
    }

    // 標頭正在等的工作在跑時不做（它做完那條執行緒會回來看）
    const auto tier = last_tier.load();
    if (!running.empty() || tier < 0)
        return false;
    // 新加的先做，停手一下就做；新加的做完才做一般的，照舊停手久一點
    const auto added = !prebuild_added_items.empty();
    auto& items = added ? prebuild_added_items : prebuild_items;
    if (items.empty())
        return false;
    const auto ready = std::max(last_demand + (added ? prebuild_added_idle_ms : prebuild_idle_ms), prebuild_next_at);
    if (now < ready) {
        wake_by(ready);
        return false;
    }

    auto track = std::move(items.front());
    items.pop_front();
    auto key = make_key(track);
    job = Job{std::move(track), std::move(key), static_cast<size_t>(tier), true, added};
    prebuild_busy = true;
    prebuild_job_running = true;
    if (prebuild_abort)
        prebuild_abort->reset();
    task = WorkerTask::prebuild;
    return true;
}

// 分組完排進佇列。媒體庫新加的排進新加的待做清單，排滿 prebuild_added_max 個之後的照一般的排
// （看清單裡現有幾個，不是這一批幾個：fb2k 可能把一次搬進來的分成好幾批通知）
void finish_group(std::deque<metadb_handle_ptr> picked, bool added)
{
    size_t folders{};
    {
        std::scoped_lock lock(state_mutex);
        prebuild_busy = false;
        if (!stopping) {
            if (!prebuild_stats.started)
                prebuild_stats.started = GetTickCount64();
            folders = picked.size();
            prebuild_stats.folders += folders;
            for (auto& track : picked) {
                if (added && prebuild_added_items.size() < prebuild_added_max)
                    prebuild_added_items.push_back(std::move(track));
                else
                    prebuild_items.push_back(std::move(track));
            }
        }
    }
    console::print(fmt::format("[Nocturne] header art prebuild: {} folders queued", folders).c_str());
    wake.notify_all();
}

// 先做完一首：記統計；被中止的放回最前面晚點重做；全部做完印一行
void finish_prebuild(Job& job, Outcome outcome)
{
    std::optional<PrebuildStats> done;
    {
        std::scoped_lock lock(state_mutex);
        prebuild_busy = false;
        prebuild_job_running = false;
        // 做過的（第一層就結束、只列了資料夾）不用停，每次開 fb2k 整份重排時很快跑完；真的 open 過的才停一下
        prebuild_next_at = outcome == Outcome::cached || outcome == Outcome::known_none || outcome == Outcome::limit
            ? 0
            : GetTickCount64() + prebuild_gap_ms;
        if (stopping)
            return;
        switch (outcome) {
        case Outcome::cached:
            ++prebuild_stats.cached;
            break;
        case Outcome::made:
            ++prebuild_stats.made;
            break;
        case Outcome::none:
            ++prebuild_stats.none;
            break;
        case Outcome::known_none:
            ++prebuild_stats.known_none;
            break;
        case Outcome::error:
            ++prebuild_stats.error;
            break;
        case Outcome::aborted:
            ++prebuild_stats.aborted;
            (job.added ? prebuild_added_items : prebuild_items).push_front(std::move(job.track));
            break;
        case Outcome::limit:
            // 這首和整份媒體庫那條剩下的都不做；新加的待做清單照做
            prebuild_stats.limit_skipped += 1 + prebuild_items.size();
            prebuild_items.clear();
            break;
        }
        if (prebuild_items.empty() && prebuild_added_items.empty() && prebuild_lists.empty()
            && prebuild_stats.started) {
            done = prebuild_stats;
            prebuild_stats = {};
        }
    }
    if (done) {
        const auto seconds = (GetTickCount64() - done->started) / 1000.0;
        // 這輪有整份媒體庫（library 只在拿整份時加）才清；媒體庫加歌的那幾輪只做新歌，其他的都沒碰到。
        // 到上限停下的那輪也不清：後面的資料夾沒走到，沒碰過不代表搬走了
        const auto dropped = done->library && !done->limit_skipped ? drop_untouched_no_art() : size_t{};
        console::print(fmt::format("[Nocturne] header art prebuild done: library {}, folders {}, made {}, cached {}, "
                                   "none {}, known none {}, error {}, aborted {}, limit skipped {}, "
                                   "stale none dropped {}, {:.1f} s",
            done->library, done->folders, done->made, done->cached, done->none, done->known_none, done->error,
            done->aborted, done->limit_skipped, dropped, seconds)
                .c_str());
    }
    wake.notify_all();
}
#endif

void worker_main(size_t index)
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
    (void)mmh::set_thread_description(GetCurrentThread(), L"[Columns UI] Header thumbnail");

    const auto com_ok = SUCCEEDED(CoInitializeEx(nullptr, COINIT_MULTITHREADED));
    auto uninitialize = wil::scope_exit([com_ok] {
        if (com_ok)
            CoUninitialize();
    });
    // factory 宣告在後面，比 CoUninitialize 先放掉
    wil::com_ptr<IWICImagingFactory> factory;
    try {
        if (com_ok)
            factory = wic::create_factory();
    } catch (...) {
    }

    load_disk();

    for (;;) {
        Job job;
        auto task = WorkerTask::job;
#ifdef NOCTURNE_HEADER_PREBUILD
        PrebuildList list;
#endif
        {
            std::unique_lock lock(state_mutex);
            for (;;) {
                if (stopping)
                    return;
                if (!queue.empty())
                    break;
                // 對照表的存檔、整理只給第一條做，兩條不會同時寫；有工作時先做工作
                if (index == 0 && maintenance_wanted.exchange(false)) {
                    task = WorkerTask::maintain;
                    break;
                }
                const auto now = GetTickCount64();
                std::optional<ULONGLONG> wake_at;
#ifdef NOCTURNE_HEADER_PREBUILD
                if (prebuild_step_locked(now, task, job, list, wake_at))
                    break;
#endif
                if (const auto dirty = index == 0 ? index_dirty_at.load() : 0) {
                    const auto due = dirty + flush_delay_ms;
                    if (now >= due) {
                        task = WorkerTask::flush;
                        break;
                    }
                    wake_at = wake_at ? std::min(*wake_at, due) : due;
                }
                if (!wake_at) {
                    wake.wait(lock);
                    continue;
                }
                wake.wait_for(lock, std::chrono::milliseconds(*wake_at - now));
            }
            if (task == WorkerTask::job) {
                job = std::move(queue.front());
                queue.pop_front();
                running.emplace_back(job.key, job.tier);
            }
        }

        if (task == WorkerTask::maintain) {
            maintain_disk();
            continue;
        }
        if (task == WorkerTask::flush) {
            flush_index();
            continue;
        }
#ifdef NOCTURNE_HEADER_PREBUILD
        if (task == WorkerTask::group) {
            finish_group(group_by_folder(*list.items), list.added);
            continue;
        }
        if (task == WorkerTask::prebuild) {
            // 整份媒體庫那條：縮圖總量到修剪後的量就停（見檔頭「閒置時先做」）。在這裡看不在 prebuild_step_locked 看，
            // 是因為那裡拿著 state_mutex，兩把鎖不同時拿
            if (!job.added && disk_reached_trim()) {
                finish_prebuild(job, Outcome::limit);
                continue;
            }
            // 背景模式：CPU、讀檔、記憶體的優先度都降到最低，不跟播放和使用者正在等的那張搶
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_BEGIN);
            const auto outcome = factory ? run_job(job, factory.get(), *prebuild_abort) : Outcome::error;
            SetThreadPriority(GetCurrentThread(), THREAD_MODE_BACKGROUND_END);
            finish_prebuild(job, outcome);
            continue;
        }
#endif

        if (factory) {
            run_job(job, factory.get(), *aborts[index]);
        } else {
            std::scoped_lock lock(state_mutex);
            record_locked(job.key, Kind::error, 0);
        }

        std::scoped_lock lock(state_mutex);
        const auto it = std::ranges::find(running, std::pair{job.key, job.tier});
        if (it != running.end())
            running.erase(it);
    }
}

void enqueue_locked(Job job)
{
    if (stopping || core_api::is_shutting_down())
        return;
#ifdef NOCTURNE_HEADER_PREBUILD
    note_demand_locked();
#endif
    // 同一首同一檔正在做：不重複排，做完欄位就拿得到
    if (std::ranges::find(running, std::pair{job.key, job.tier}) != running.end())
        return;
    // 排隊中還沒開始的舊要求丟掉，新的排最前面
    queue.clear();
    queue.push_back(std::move(job));
    if (workers.empty()) {
#ifdef NOCTURNE_HEADER_PREBUILD
        prebuild_abort = std::make_unique<abort_callback_impl>();
#endif
        for (size_t i = 0; i < worker_count; ++i) {
            aborts[i] = std::make_unique<abort_callback_impl>();
            workers.emplace_back(worker_main, i);
        }
    }
    wake.notify_one();
}

// 清單一變就先準備（計畫書 Step 4）：作用中清單焦點那首（沒有焦點時第一首）排進背景，標頭還沒來問就開始做
// （Album list 送完歌，標頭要到 +10～50 ms 才問）。只在主執行緒，由 queue_prefetch 排進來：
// Album list 送歌是先清空、再加入、核心再動焦點，都在同一段裡，整段做完才看焦點在哪
void prefetch()
{
    prefetch_queued = false;
    const auto tier = last_tier.load();
    if (tier < 0 || core_api::is_shutting_down())
        return;
    const auto api = playlist_manager::get();
    const auto active = api->get_active_playlist();
    if (active == pfc_infinite)
        return;
    auto item = api->playlist_get_focus_item(active);
    if (item == pfc_infinite)
        item = 0;
    metadb_handle_ptr track;
    if (!api->playlist_get_item_handle(track, active, item))
        return;
    auto key = make_key(track);
    const auto size_index = static_cast<size_t>(tier);

    std::scoped_lock lock(state_mutex);
    // 剛確認過、欄位直接答得出來的，或已經排著的，不用再排
    if (const auto it = records.find(key); it != records.end() && GetTickCount64() - it->second.confirmed <= fresh_ms
        && (it->second.kind != Kind::art || find_thumb_locked(it->second.fingerprint, size_index)))
        return;
    if (std::ranges::any_of(queue, [&](const Job& job) { return job.key == key && job.tier == size_index; }))
        return;
    enqueue_locked(Job{std::move(track), std::move(key), size_index});
}

void queue_prefetch()
{
    if (last_tier.load() >= 0 && !prefetch_queued.exchange(true))
        fb2k::inMainThread([] { prefetch(); });
}

bool is_active_playlist(size_t playlist)
{
    return playlist == playlist_manager::get()->get_active_playlist();
}

class PlaylistCallback : public playlist_callback_impl_base {
public:
    PlaylistCallback()
        : playlist_callback_impl_base(flag_on_items_added | flag_on_playlist_activate | flag_on_item_focus_change)
    {
    }

    void on_items_added(size_t playlist, size_t, metadb_handle_list_cref, const bit_array&) override
    {
        if (is_active_playlist(playlist))
            queue_prefetch();
    }
    void on_playlist_activate(size_t, size_t) override { queue_prefetch(); }
    void on_item_focus_change(size_t playlist, size_t, size_t) override
    {
        if (is_active_playlist(playlist))
            queue_prefetch();
    }
};

// 曲目資訊改了（改標籤、換內嵌圖）：那幾首的確認紀錄丟掉，欄位下次先回「wait」、背景重新確認。
// 從 hook 來的（播放統計這類，不改檔案）不管，封面不會因此換
class MetadbIoCallback : public metadb_io_callback_dynamic_impl_base {
public:
    void on_changed_sorted(metadb_handle_list_cref items, bool fromhook) noexcept override
    {
        if (fromhook)
            return;
        const auto count = items.get_count();
        std::scoped_lock lock(state_mutex);
        if (records.empty())
            return;
        // 一次改很多首（重新掃描曲庫這類）：全部重新確認，不一首一首組 key
        if (count > 1000) {
            records.clear();
            return;
        }
        for (size_t i = 0; i < count; ++i)
            records.erase(make_key(items[i]));
    }
};

#ifdef NOCTURNE_HEADER_PREBUILD
// 媒體庫加了歌（fb2k 開著時補下載、搬進曲庫）：整份媒體庫拿過之後，新的歌排進新加的待做清單。只在主執行緒
class LibraryCallback : public library_callback_dynamic_impl_base {
public:
    void on_items_added(metadb_handle_list_cref items) override
    {
        {
            std::scoped_lock lock(state_mutex);
            if (stopping || !prebuild_library_seen)
                return;
            auto list = std::make_shared<metadb_handle_list>();
            list->add_items(items);
            prebuild_lists.push_back(PrebuildList{std::move(list), true});
        }
        wake.notify_all();
    }
};

std::unique_ptr<LibraryCallback> library_callback;
#endif

std::unique_ptr<PlaylistCallback> playlist_callback;
std::unique_ptr<MetadbIoCallback> metadb_callback;

class HeaderThumbInitQuit : public initquit {
public:
    void on_init() override
    {
        playlist_callback = std::make_unique<PlaylistCallback>();
        metadb_callback = std::make_unique<MetadbIoCallback>();
#ifdef NOCTURNE_HEADER_PREBUILD
        library_callback = std::make_unique<LibraryCallback>();
#endif
    }

    void on_quit() override
    {
        playlist_callback.reset();
        metadb_callback.reset();
#ifdef NOCTURNE_HEADER_PREBUILD
        library_callback.reset();
#endif

        std::vector<std::thread> joining;
        {
            std::scoped_lock lock(state_mutex);
            stopping = true;
            queue.clear();
            for (auto& abort : aborts) {
                if (abort)
                    abort->abort();
            }
#ifdef NOCTURNE_HEADER_PREBUILD
            prebuild_items.clear();
            prebuild_added_items.clear();
            prebuild_lists.clear();
            if (prebuild_abort)
                prebuild_abort->abort();
#endif
            joining.swap(workers);
        }
        wake.notify_all();
        for (auto& worker : joining)
            worker.join();

        // 背景執行緒都停了：還沒存的對照表在這裡寫
        if (index_dirty_at.load())
            flush_index();

        std::scoped_lock lock(state_mutex);
        records.clear();
        thumbs.clear();
    }
};

initquit_factory_t<HeaderThumbInitQuit> header_thumb_initquit;

} // namespace

std::string field_text(size_t tier, const metadb_handle_ptr& track)
{
    if (tier >= tier_sizes.size() || !track.is_valid())
        return "error";
    last_tier = static_cast<int>(tier);
    auto key = make_key(track);

    std::scoped_lock lock(state_mutex);
#ifdef NOCTURNE_HEADER_PREBUILD
    // 標頭在用：先做的停一下；第一次來問時排好什麼時候去拿媒體庫清單
    note_demand_locked();
    if (!prebuild_list_requested && !prebuild_list_due) {
        prebuild_list_due = GetTickCount64() + prebuild_start_delay_ms;
        wake.notify_all();
    }
#endif
    if (const auto it = records.find(key); it != records.end() && GetTickCount64() - it->second.confirmed <= fresh_ms) {
        const auto& record = it->second;
        if (record.kind == Kind::none)
            return "none";
        if (record.kind == Kind::error)
            return "error";
        if (const auto answer = find_thumb_locked(record.fingerprint, tier))
            return *answer;
    }
    enqueue_locked(Job{track, std::move(key), tier});
    return "wait";
}

} // namespace cui::header_thumb
