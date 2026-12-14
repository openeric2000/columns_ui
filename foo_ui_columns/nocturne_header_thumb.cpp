#include "pch.h"

#include <condition_variable>
#include <deque>
#include <list>
#include <mutex>
#include <thread>

#include "nocturne_header_thumb.h"
#include "wic.h"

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

// ---- 指紋 ----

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

uint64_t sample_fingerprint(const void* data, size_t size)
{
    const auto* bytes = static_cast<const uint8_t*>(data);
    uint8_t length[8]{};
    for (size_t i = 0; i < 8; ++i)
        length[i] = static_cast<uint8_t>(static_cast<uint64_t>(size) >> (8 * i));
    auto hash = fnv1a(length, sizeof(length), 14695981039346656037ull);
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
};

std::mutex state_mutex;
std::condition_variable wake;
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

void run_job(const Job& job, IWICImagingFactory* factory, abort_callback& abort)
{
    album_art_data_ptr data;
    try {
        const pfc::list_single_ref_t<metadb_handle_ptr> items(job.track);
        const pfc::list_single_ref_t<GUID> ids(album_art_ids::cover_front);
        const auto instance = album_art_manager_v2::get()->open(items, ids, abort);
        if (!instance->query(album_art_ids::cover_front, data, abort))
            data.release();
    } catch (const exception_aborted&) {
        return;
    } catch (const exception_album_art_not_found&) {
        data.release();
    } catch (...) {
        std::scoped_lock lock(state_mutex);
        record_locked(job.key, Kind::error, 0);
        return;
    }

    if (!data.is_valid() || data->get_size() == 0) {
        std::scoped_lock lock(state_mutex);
        record_locked(job.key, Kind::none, 0);
        return;
    }

    const auto fingerprint = sample_fingerprint(data->get_ptr(), data->get_size());
    {
        std::scoped_lock lock(state_mutex);
        if (bad_images.contains(fingerprint)) {
            record_locked(job.key, Kind::error, fingerprint);
            return;
        }
        if (find_thumb_locked(fingerprint, job.tier)) {
            record_locked(job.key, Kind::art, fingerprint);
            return;
        }
    }

    std::shared_ptr<const std::string> answer;
    try {
        const auto image = make_thumb(factory, data->get_ptr(), data->get_size(), tier_sizes[job.tier]);
        answer = std::make_shared<const std::string>(make_answer(fingerprint, image));
    } catch (...) {
    }

    std::scoped_lock lock(state_mutex);
    if (!answer) {
        bad_images.insert(fingerprint);
        record_locked(job.key, Kind::error, fingerprint);
        return;
    }
    add_thumb_locked(fingerprint, job.tier, std::move(answer));
    record_locked(job.key, Kind::art, fingerprint);
}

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

    for (;;) {
        Job job;
        {
            std::unique_lock lock(state_mutex);
            wake.wait(lock, [] { return stopping || !queue.empty(); });
            if (stopping)
                return;
            job = std::move(queue.front());
            queue.pop_front();
            running.emplace_back(job.key, job.tier);
        }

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
    // 同一首同一檔正在做：不重複排，做完欄位就拿得到
    if (std::ranges::find(running, std::pair{job.key, job.tier}) != running.end())
        return;
    // 排隊中還沒開始的舊要求丟掉，新的排最前面
    queue.clear();
    queue.push_back(std::move(job));
    if (workers.empty()) {
        for (size_t i = 0; i < worker_count; ++i) {
            aborts[i] = std::make_unique<abort_callback_impl>();
            workers.emplace_back(worker_main, i);
        }
    }
    wake.notify_one();
}

class HeaderThumbInitQuit : public initquit {
public:
    void on_quit() override
    {
        std::vector<std::thread> joining;
        {
            std::scoped_lock lock(state_mutex);
            stopping = true;
            queue.clear();
            for (auto& abort : aborts) {
                if (abort)
                    abort->abort();
            }
            joining.swap(workers);
        }
        wake.notify_all();
        for (auto& worker : joining)
            worker.join();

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
    auto key = make_key(track);

    std::scoped_lock lock(state_mutex);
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
