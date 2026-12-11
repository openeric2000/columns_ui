#include "pch.h"

#if __has_include("nocturne_build_info.h")
#include "nocturne_build_info.h"
#endif

#include "now_playing_dsd_source.h"
#include "now_playing_early_switch.h"
#include "now_playing_position_fix.h"
#if defined(NOCTURNE_BUILD_DEV)
#include "config_vars.h"
#endif

#include <deque>

// DSD 時鐘「定錨後照回報位置＋0.92 秒校正」只編進這台（219 的 HoloAudio ASIO 量的）的環境：個人版、219／169 開發版。
// 筆電版是開發版程式碼，建置腳本 -Install laptop 時多定義 NOCTURNE_BUILD_LAPTOP 分開（2026-12-11 Step 10）
#if defined(NOCTURNE_BUILD_PERSONAL) || (defined(NOCTURNE_BUILD_DEV) && !defined(NOCTURNE_BUILD_LAPTOP))
#define NOCTURNE_DAC_LAG_MEASURED
#endif

// 播 DSD 時給 VU／頻譜用的 PCM，說明見 now_playing_dsd_source.h

namespace cui::dsd_source {

namespace {


constexpr double pi = 3.14159265358979323846;

// 記憶體裡保留「播放位置往前 keep_before_s 秒到往後 read_ahead_s 秒」
constexpr double keep_before_s = 0.5;
constexpr double read_ahead_s = 1.0;
// 跳轉後從目標往前這麼多秒開始讀（濾波器要先吃一點資料，VU 也要往前看一小段）
constexpr double seek_back_s = 0.3;
// 每次讀多少（秒）。存貨少於 read_ahead_s − read_step_s 才開始補，一次補到滿（2026-11-30：原本每格都補一點，一秒讀檔解碼 60 多次）
constexpr double read_step_s = 0.125;
// 播放位置往前的部分多出這麼多秒才丟：丟的時候整個陣列往前搬（約 0.5 MB），原本每格都搬、主執行緒拿鎖時要等它
constexpr double trim_slack_s = 0.25;
// 沒人要資料超過這麼久就關檔、停下來（展開頁收合、換到不用 VU 的模式）
constexpr ULONGLONG idle_ms = 1000;
// 聲音與畫面的時間差（秒，加在播放位置上）：219（PCM、Null Output）六首 DSD 對照 fb2k 給視覺化的資料，
// 不補正時只差約 5 ms（2026-11-17），所以是 0。2026-11-30 219 ASIO（SACD 輸出設 PCM）對照也是 −5 ms；
// ASIO 原生 DSD 的問題不是固定差，是 fb2k 回報的位置亂跳，見 PositionClock
constexpr double playback_offset_s = 0.0;
// 轉出來的音量倍數：219 對照 foo_input_sacd 轉的 PCM，DSD 全部 1＝1.0 時剛好低 6.0 dB
// （它把 50% 調變當 0 dBFS，SACD 的慣例），所以乘 2
constexpr float output_gain = 2.0f;

uint16_t be16(const uint8_t* p) { return static_cast<uint16_t>((p[0] << 8) | p[1]); }
uint32_t be32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[0]) << 24) | (static_cast<uint32_t>(p[1]) << 16) | (static_cast<uint32_t>(p[2]) << 8) | p[3];
}
uint64_t be64(const uint8_t* p) { return (static_cast<uint64_t>(be32(p)) << 32) | be32(p + 4); }
uint32_t le32(const uint8_t* p)
{
    return (static_cast<uint32_t>(p[3]) << 24) | (static_cast<uint32_t>(p[2]) << 16) | (static_cast<uint32_t>(p[1]) << 8) | p[0];
}
uint64_t le64(const uint8_t* p) { return (static_cast<uint64_t>(le32(p + 4)) << 32) | le32(p); }

bool read_at(HANDLE file, uint64_t offset, void* buffer, DWORD size)
{
    LARGE_INTEGER position{};
    position.QuadPart = static_cast<LONGLONG>(offset);
    if (!SetFilePointerEx(file, position, nullptr, FILE_BEGIN))
        return false;
    DWORD got{};
    return ReadFile(file, buffer, size, &got, nullptr) && got == size;
}

// ---- 檔頭 ----

struct Format {
    uint64_t data_start{};
    // 每聲道的資料位元組數
    uint64_t bytes_per_channel{};
    // DSD 取樣率（每聲道每秒位元數，DSD64＝2822400）
    unsigned sample_rate{};
    unsigned channels{};
    // DSF 每樣本位元數＝1：一個位元組裡時間較早的在低位元；DFF 一律高位元在前
    bool lsb_first{};
    // DSF：每聲道 block_size 位元組一塊輪流排；DFF：聲道逐位元組交錯
    bool block_interleaved{};
    unsigned block_size{};
};

// DSF：DSD 區塊（28 bytes）→ fmt 區塊 → data 區塊
std::optional<Format> parse_dsf(HANDLE file)
{
    uint8_t header[28 + 52]{};
    if (!read_at(file, 0, header, sizeof(header)) || memcmp(header, "DSD ", 4) != 0 || memcmp(header + 28, "fmt ", 4) != 0)
        return {};

    // fmt：ID(4) 大小(8) 版本(4) 格式(4) 聲道配置(4) 聲道數(4) 取樣率(4) 每樣本位元數(4) 樣本數(8) 區塊大小(4) 保留(4)
    const auto* fmt = header + 28;
    const auto fmt_size = le64(fmt + 4);
    const auto format_id = le32(fmt + 16);
    const auto channels = le32(fmt + 24);
    const auto rate = le32(fmt + 28);
    const auto bits = le32(fmt + 32);
    const auto sample_count = le64(fmt + 36);
    const auto block = le32(fmt + 44);
    if (format_id != 0 || block == 0 || channels == 0 || (bits != 1 && bits != 8))
        return {};

    const auto data_offset = 28 + fmt_size;
    uint8_t data[12]{};
    if (!read_at(file, data_offset, data, sizeof(data)) || memcmp(data, "data", 4) != 0)
        return {};

    Format format;
    format.data_start = data_offset + 12;
    format.sample_rate = rate;
    format.channels = channels;
    format.lsb_first = bits == 1;
    format.block_interleaved = true;
    format.block_size = block;
    const auto data_size = le64(data + 4) > 12 ? le64(data + 4) - 12 : 0;
    format.bytes_per_channel = std::min<uint64_t>(sample_count / 8, data_size / channels);
    return format;
}

// DFF（DSDIFF）：FRM8 底下 PROP（SND：FS、CHNL、CMPR）與 DSD 區塊；大小都是大端序、區塊補到偶數
std::optional<Format> parse_dff(HANDLE file, uint64_t file_size)
{
    uint8_t header[16]{};
    if (!read_at(file, 0, header, sizeof(header)) || memcmp(header, "FRM8", 4) != 0 || memcmp(header + 12, "DSD ", 4) != 0)
        return {};

    const auto end = std::min<uint64_t>(file_size, 12 + be64(header + 4));
    Format format;
    bool have_prop{};
    bool uncompressed{};
    uint64_t position = 16;
    while (position + 12 <= end) {
        uint8_t chunk[12]{};
        if (!read_at(file, position, chunk, sizeof(chunk)))
            return {};
        const auto size = be64(chunk + 4);
        const auto body = position + 12;

        if (memcmp(chunk, "PROP", 4) == 0) {
            std::vector<uint8_t> prop(static_cast<size_t>(std::min<uint64_t>(size, 64 * 1024)));
            if (prop.size() < 4 || !read_at(file, body, prop.data(), static_cast<DWORD>(prop.size()))
                || memcmp(prop.data(), "SND ", 4) != 0)
                return {};
            size_t p = 4;
            while (p + 12 <= prop.size()) {
                const auto* sub = prop.data() + p;
                const auto sub_size = be64(sub + 4);
                if (sub_size > prop.size() - p - 12)
                    break;
                const auto* sub_body = sub + 12;
                if (memcmp(sub, "FS  ", 4) == 0 && sub_size >= 4)
                    format.sample_rate = be32(sub_body);
                else if (memcmp(sub, "CHNL", 4) == 0 && sub_size >= 2)
                    format.channels = be16(sub_body);
                else if (memcmp(sub, "CMPR", 4) == 0 && sub_size >= 4)
                    uncompressed = memcmp(sub_body, "DSD ", 4) == 0;
                p += 12 + static_cast<size_t>(sub_size) + static_cast<size_t>(sub_size & 1);
            }
            have_prop = true;
        } else if (memcmp(chunk, "DSD ", 4) == 0) {
            if (!have_prop || !uncompressed || format.channels == 0)
                return {};
            format.data_start = body;
            format.bytes_per_channel = std::min(size, end - body) / format.channels;
            return format;
        } else if (memcmp(chunk, "DST ", 4) == 0) {
            // DST 壓縮不支援（曲庫目前沒有）
            return {};
        }
        position = body + size + (size & 1);
    }
    return {};
}

bool has_extension(const std::wstring& path, const wchar_t* extension)
{
    const auto length = wcslen(extension);
    return path.size() > length && _wcsicmp(path.c_str() + path.size() - length, extension) == 0;
}

std::optional<std::wstring> local_path_of(const metadb_handle_ptr& track)
{
    pfc::string8 native;
    if (!track.is_valid() || !filesystem::g_get_native_path(track->get_path(), native) || native.is_empty())
        return {};

    auto path = mmh::to_utf16(native.c_str());
    if (!has_extension(path, L".dff") && !has_extension(path, L".dsf"))
        return {};
    if (path.size() < 3 || path[1] != L':')
        return {};
    const wchar_t root[] = {path[0], L':', L'\\', 0};
    if (GetDriveType(root) != DRIVE_FIXED)
        return {};
    return path;
}

// 副檔名是不是 .dff／.dsf（只看路徑字串，網路分享、網路磁碟也算）。判斷「這首會不會晚」用（StallWatch）：
// 原本跟 VU 讀檔共用 is_candidate（只限本機硬碟），朋友版、筆電版從網路分享播 DSD，Step 1～9 都不會啟動（2026-12-11 Step 10）
bool is_dsd_file(const metadb_handle_ptr& track)
{
    if (!track.is_valid())
        return false;
    const std::string_view path = track->get_path();
    const auto ends_with = [&](const char* extension) {
        const auto length = strlen(extension);
        return path.size() > length && _stricmp(path.data() + path.size() - length, extension) == 0;
    };
    return ends_with(".dff") || ends_with(".dsf");
}

// ---- DSD → 44.1 kHz ----
// 三段：位元組查表 FIR（64 個位元，除 8）→ FIR 降到 88.2 kHz → FIR 降到 44.1 kHz。
// DSD 的雜訊集中在 20 kHz 以上而且很大聲，最後一段要確實擋到 22 kHz 以上，不然安靜段落的指針與頻譜高頻會浮起來

// Blackman 窗的低通，直流增益 1；cutoff 是截止頻率 ÷ 取樣率
std::vector<float> lowpass(size_t taps, double cutoff)
{
    std::vector<double> h(taps);
    const double m = static_cast<double>(taps - 1);
    double sum{};
    for (size_t i = 0; i < taps; ++i) {
        const double x = static_cast<double>(i) - m / 2;
        const double sinc = x == 0 ? 2 * cutoff : std::sin(2 * pi * cutoff * x) / (pi * x);
        const double window = 0.42 - 0.5 * std::cos(2 * pi * i / m) + 0.08 * std::cos(4 * pi * i / m);
        h[i] = sinc * window;
        sum += h[i];
    }
    std::vector<float> result(taps);
    for (size_t i = 0; i < taps; ++i)
        result[i] = static_cast<float>(h[i] / sum);
    return result;
}

// 每 factor 個輸入算一個輸出的 FIR（係數對稱，不用管方向）
class Decimator {
public:
    void init(std::vector<float> taps, unsigned factor)
    {
        m_taps = std::move(taps);
        m_factor = factor;
        reset();
    }

    void reset()
    {
        m_history.assign(m_taps.size() * 2, 0.f);
        m_position = 0;
        m_phase = 0;
    }

    bool push(float value, float& out)
    {
        const auto n = m_taps.size();
        // 存兩份，m_history[m_position, m_position + n) 永遠是由舊到新、連續的
        m_history[m_position] = value;
        m_history[m_position + n] = value;
        if (++m_position == n)
            m_position = 0;
        if (++m_phase < m_factor)
            return false;
        m_phase = 0;
        const float* history = m_history.data() + m_position;
        float sum{};
        for (size_t i = 0; i < n; ++i)
            sum += m_taps[i] * history[i];
        out = sum;
        return true;
    }

private:
    std::vector<float> m_taps;
    std::vector<float> m_history;
    size_t m_position{};
    unsigned m_factor{1};
    unsigned m_phase{};
};

constexpr size_t stage1_bytes = 8;

struct Converter {
    // 第一段：最近 8 個位元組各自查表相加。table[k][b]＝第 k 舊的位元組是 b 時的貢獻
    std::array<std::array<float, 256>, stage1_bytes> table{};
    std::array<uint8_t, 256> reverse{};
    bool lsb_first{};
    // 每聲道最近 8 個位元組（環狀）與後兩段
    struct Channel {
        std::array<uint8_t, stage1_bytes> bytes{};
        size_t next{};
        Decimator stage2;
        Decimator stage3;
    };
    std::array<Channel, 2> channels;

    void init(const Format& format)
    {
        lsb_first = format.lsb_first;
        // 第一段：截止約取樣率的 1/35（DSD64 約 80 kHz），擋掉會折回去的那一帶
        const auto h1 = lowpass(stage1_bytes * 8, 1.0 / 35.0);
        for (size_t k = 0; k < stage1_bytes; ++k) {
            for (int b = 0; b < 256; ++b) {
                float sum{};
                for (int t = 0; t < 8; ++t) {
                    // 位元組裡第 t 個（時間順序，高位元在前）；越新的位元年紀越小
                    const auto bit = (b >> (7 - t)) & 1;
                    sum += h1[k * 8 + 7 - t] * (bit ? 1.f : -1.f);
                }
                table[k][b] = sum;
            }
        }
        for (int b = 0; b < 256; ++b) {
            int r{};
            for (int i = 0; i < 8; ++i)
                r |= ((b >> i) & 1) << (7 - i);
            reverse[b] = static_cast<uint8_t>(r);
        }

        const auto rate1 = format.sample_rate / 8.0;
        const auto factor2 = static_cast<unsigned>(std::lround(rate1 / 88200.0));
        for (auto& channel : channels) {
            channel.stage2.init(lowpass(12 * factor2, 40000.0 / rate1), factor2);
            channel.stage3.init(lowpass(127, 21500.0 / 88200.0), 2);
        }
        reset();
    }

    void reset()
    {
        for (auto& channel : channels) {
            // 0x69 是 DSD 的靜音樣式（平均為 0）
            channel.bytes.fill(0x69);
            channel.next = 0;
            channel.stage2.reset();
            channel.stage3.reset();
        }
    }

    // 吃一個位元組；有 44.1 kHz 的輸出時寫到 out
    bool push(int index, uint8_t byte, float& out)
    {
        auto& channel = channels[index];
        channel.bytes[channel.next] = lsb_first ? reverse[byte] : byte;
        float value{};
        for (size_t k = 0; k < stage1_bytes; ++k)
            value += table[k][channel.bytes[(channel.next + stage1_bytes - k) % stage1_bytes]];
        channel.next = (channel.next + 1) % stage1_bytes;
        float mid{};
        if (!channel.stage2.push(value, mid))
            return false;
        return channel.stage3.push(mid, out);
    }
};

// ---- 背景執行緒 ----

struct Shared {
    std::mutex mutex;
    std::condition_variable wake;
    bool quit{};
    // 主執行緒要的：檔案、播到哪、最後一次要的時間
    std::wstring want_path;
    double want_seconds{};
    ULONGLONG want_tick{};
    // 已轉好的：哪個檔、第一個樣本的編號（44.1 kHz）、雙聲道交錯的樣本
    std::wstring ready_path;
    int64_t ready_start{};
    std::vector<float> ready;
};

Shared g_shared;
std::thread g_thread;

class Worker {
public:
    void run()
    {
        std::unique_lock lock(g_shared.mutex);
        while (!g_shared.quit) {
            // 檔案還開著：每 20 ms 看一次，太久沒人要資料（idle_ms）就關檔。
            // 已經沒開檔：沒有要收的東西，一直等到 read() 或結束時叫醒（2026-11-30，原本停止時也每 20 ms 醒一次）
            if (!m_busy) {
                if (m_file)
                    g_shared.wake.wait_for(lock, std::chrono::milliseconds(20));
                else
                    g_shared.wake.wait(lock);
            }
            if (g_shared.quit)
                break;

            const bool idle = g_shared.want_path.empty() || GetTickCount64() - g_shared.want_tick > idle_ms;
            if (idle) {
                m_busy = false;
                if (m_file) {
                    m_file.reset();
                    m_path.clear();
                    g_shared.ready_path.clear();
                    g_shared.ready.clear();
                }
                continue;
            }

            const auto path = g_shared.want_path;
            const auto seconds = g_shared.want_seconds;
            lock.unlock();
            step(path, seconds);
            lock.lock();
        }
    }

private:
    void open(const std::wstring& path)
    {
        m_file.reset();
        m_format.reset();
        m_path = path;
        wil::unique_hfile file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
            nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr));
        LARGE_INTEGER size{};
        if (!file || !GetFileSizeEx(file.get(), &size))
            return;

        auto format = has_extension(path, L".dsf") ? parse_dsf(file.get())
                                                   : parse_dff(file.get(), static_cast<uint64_t>(size.QuadPart));
        // 只支援雙聲道、DSD64／128／256
        if (!format || format->channels != 2)
            return;
        const auto ratio = format->sample_rate / (output_rate * 64u);
        if (format->sample_rate % (output_rate * 64u) != 0 || (ratio != 1 && ratio != 2 && ratio != 4))
            return;

        m_format = format;
        m_bytes_per_output = format->sample_rate / output_rate / 8;
        m_converter.init(*format);
        m_file = std::move(file);
        m_decoded = false;
    }

    // 從 sample（44.1 kHz 的樣本編號）開始重新轉
    void restart(int64_t sample)
    {
        m_converter.reset();
        m_next_byte = static_cast<uint64_t>(sample) * m_bytes_per_output;
        m_next_sample = sample;
        m_decoded = true;
        std::scoped_lock lock(g_shared.mutex);
        g_shared.ready_path = m_path;
        g_shared.ready_start = sample;
        g_shared.ready.clear();
    }

    void step(const std::wstring& path, double seconds)
    {
        if (path != m_path)
            open(path);
        if (!m_file || !m_format) {
            m_busy = false;
            return;
        }

        const auto want = static_cast<int64_t>(seconds * output_rate);
        int64_t ready_start{};
        {
            std::scoped_lock lock(g_shared.mutex);
            ready_start = g_shared.ready_start;
        }
        // 第一次、往回跳、往前跳太遠：從目標往前一點重新開始
        if (!m_decoded || want < ready_start || want > m_next_sample + static_cast<int64_t>(0.5 * output_rate))
            restart(std::max<int64_t>(0, want - static_cast<int64_t>(seek_back_s * output_rate)));

        const auto total_samples = static_cast<int64_t>(m_format->bytes_per_channel / m_bytes_per_output);
        const auto target = std::min(total_samples, want + static_cast<int64_t>(read_ahead_s * output_rate));
        // 沒在補的時候，存貨還夠（少於 read_step_s 秒的缺口）就先不補；檔尾那段照常補到底
        const auto refill_at
            = target == total_samples ? target : target - static_cast<int64_t>(read_step_s * output_rate);
        if (m_next_sample >= (m_busy ? target : refill_at)) {
            m_busy = false;
            trim(want);
            return;
        }

        const auto count = std::min<int64_t>(target - m_next_sample, static_cast<int64_t>(read_step_s * output_rate));
        if (!decode(static_cast<size_t>(count), m_pcm)) {
            m_busy = false;
            return;
        }
        {
            std::scoped_lock lock(g_shared.mutex);
            if (g_shared.ready_path == m_path)
                g_shared.ready.insert(g_shared.ready.end(), m_pcm.begin(), m_pcm.end());
        }
        m_next_sample += static_cast<int64_t>(m_pcm.size() / 2);
        trim(want);
        m_busy = m_next_sample < target;
    }

    // 丟掉播放位置往前 keep_before_s 秒以前的
    void trim(int64_t want)
    {
        std::scoped_lock lock(g_shared.mutex);
        const auto keep_from = want - static_cast<int64_t>(keep_before_s * output_rate);
        const auto drop = std::min<int64_t>(keep_from - g_shared.ready_start, static_cast<int64_t>(g_shared.ready.size() / 2));
        if (drop > static_cast<int64_t>(trim_slack_s * output_rate)) {
            g_shared.ready.erase(g_shared.ready.begin(), g_shared.ready.begin() + drop * 2);
            g_shared.ready_start += drop;
        }
    }

    // 讀 count 個輸出樣本份量的 DSD，轉成雙聲道交錯的 44.1 kHz
    bool decode(size_t count, std::vector<float>& pcm)
    {
        const auto& format = *m_format;
        const auto bytes = count * m_bytes_per_output;
        // 暫存陣列跟著 Worker 重複用，不每次配置
        auto& left = m_left;
        auto& right = m_right;
        auto& raw = m_raw;
        left.resize(bytes);
        right.resize(bytes);

        if (format.block_interleaved) {
            // DSF：涵蓋這段的那幾組（每組＝每聲道各一塊）整段讀進來，每組左右各複製一段
            //（原本逐位元組算除法與餘數，DSD64 一秒七十萬次）
            const auto block = static_cast<uint64_t>(format.block_size);
            const auto first_group = m_next_byte / block;
            const auto last_group = (m_next_byte + bytes - 1) / block;
            const auto group_bytes = block * format.channels;
            raw.resize(static_cast<size_t>((last_group - first_group + 1) * group_bytes));
            if (!read_at(m_file.get(), format.data_start + first_group * group_bytes, raw.data(), static_cast<DWORD>(raw.size())))
                return false;
            size_t done{};
            auto within = m_next_byte % block;
            for (auto group = first_group; done < bytes; ++group, within = 0) {
                const auto take = static_cast<size_t>(std::min<uint64_t>(block - within, bytes - done));
                const auto* base = raw.data() + static_cast<size_t>((group - first_group) * group_bytes + within);
                std::memcpy(left.data() + done, base, take);
                std::memcpy(right.data() + done, base + block, take);
                done += take;
            }
        } else {
            // DFF：聲道逐位元組交錯
            raw.resize(bytes * format.channels);
            if (!read_at(m_file.get(), format.data_start + m_next_byte * format.channels, raw.data(), static_cast<DWORD>(raw.size())))
                return false;
            for (size_t i = 0; i < bytes; ++i) {
                left[i] = raw[i * format.channels];
                right[i] = raw[i * format.channels + 1];
            }
        }
        m_next_byte += bytes;

        pcm.resize(count * 2);
        size_t out_left{};
        size_t out_right{};
        for (size_t i = 0; i < bytes; ++i) {
            float value{};
            if (m_converter.push(0, left[i], value) && out_left < count)
                pcm[2 * out_left++] = value * output_gain;
            if (m_converter.push(1, right[i], value) && out_right < count)
                pcm[2 * out_right++ + 1] = value * output_gain;
        }
        pcm.resize(std::min(out_left, out_right) * 2);
        return true;
    }

    wil::unique_hfile m_file;
    std::wstring m_path;
    std::optional<Format> m_format;
    Converter m_converter;
    unsigned m_bytes_per_output{8};
    uint64_t m_next_byte{};
    int64_t m_next_sample{};
    bool m_decoded{};
    bool m_busy{};
    std::vector<uint8_t> m_left;
    std::vector<uint8_t> m_right;
    std::vector<uint8_t> m_raw;
    std::vector<float> m_pcm;
};

void ensure_thread()
{
    if (g_thread.joinable())
        return;
    g_thread = std::thread([] {
        Worker worker;
        worker.run();
    });
}

class DsdSourceInitQuit : public initquit {
public:
    void on_init() override {}
    void on_quit() override
    {
        {
            std::scoped_lock lock(g_shared.mutex);
            g_shared.quit = true;
        }
        g_shared.wake.notify_all();
        if (g_thread.joinable())
            g_thread.join();
    }
};

initquit_factory_t<DsdSourceInitQuit> g_dsd_source_initquit;

// 播放位置的平滑時鐘（2026-11-30）：ASIO 送原生 DSD 時，fb2k 回報的播放位置會亂跳——開播頭 1.4 秒和播放中偶爾
// 一次往前跳約 1 秒、接著約 1 秒裡「走 187 ms 又彈回」，聲音本身沒跳；VU 照著讀就會提早反應、同一小段重播好幾次
// （219 ASIO 實測，PCM 模式完全沒有）。異常都是回報的比實際超前，所以用時鐘一比一往前推，位置取最近 window_s 秒
// 「回報位置 − 時鐘」的第 10 百分位：超前的異常佔到 9 成也濾得掉，正常抖動（±14 ms）只偏約 10 ms。
// 第 25 百分位時，開播頭 1.7 秒（回報位置比實際超前約 1.1 秒、慢慢收回來）比原始位置晚約 0.4 秒才收斂。
// 換歌、跳轉、暫停、停止時清掉重來，不等百分位慢慢跟上。只在主執行緒用
// 2026-11-30 晚：使用者聽到播放中按下一首後指針晚 1～2 秒才動。219 紀錄：換歌後 fb2k 回報的位置走到 0.2～0.3 秒就停約 1.1 秒，
// 之後整首都比時鐘慢約 1.1 秒（看了 30 秒都是），第 10 百分位跟著一起慢；對照檔案本身的音量，VU 晚約 1.1 秒（從停止開始播時準）。
// 原本以為那 1.1 秒聲音也停了（重新緩衝），使用者聽起來聲音沒停，所以試「定錨」：清掉重來後第一筆回報位置就定下來，
// 之後只靠時鐘一比一推，回報停住、往前跳都不跟；差超過 jump_s 才重新定錨。開發版有開關可對照，release 一律定錨
// 2026-12-11 用麥克風量：第一筆定錨的時鐘比聲音早，PCM 接 DSD 約 1.02 秒（DAC 切模式真的靜音）、其他開始方式 0.12～0.23 秒
// （從停止開始播也早，不是準的）。所以開頭等 DAC、定錨 3 秒後再照回報的位置校正一次，見 hold_for_dac、settle
bool anchor_wanted();

#if defined(NOCTURNE_BUILD_DEV)
// Step 9-1（2026-12-11，開發版）：每次定錨記下這是哪種開始，以及之後 trace_s 秒 fb2k 回報的位置在哪裡停住、停多久、
// 有沒有往前跳，最後印「時鐘 − 回報」，拿去跟麥克風量到的時鐘誤差對照（哪幾種開始 fb2k 的停住跟聲音一致）
class AnchorTrace {
public:
    // 回呼裡記下接下來這次定錨是哪種開始
    void set_kind(std::string kind) { m_kind = std::move(kind); }
    void start(double now, double reported, double anchor, const char* how)
    {
        // 上一次還沒印完的先印（它會清掉種類，這次的要留著）
        auto kind = std::move(m_kind);
        flush();
        m_kind = std::move(kind);
        m_active = true;
        m_how = how;
        m_t0 = now;
        m_first = reported;
        m_anchor = anchor;
        m_last_t = now;
        m_last_r = reported;
        m_flat_since = -1;
        m_events.clear();
        m_count = 1;
    }
    void sample(double now, double reported)
    {
        if (!m_active || now <= m_last_t)
            return;
        const auto dr = reported - m_last_r;
        const auto dt = now - m_last_t;
        ++m_count;
        if (std::abs(dr) < 0.002) {
            if (m_flat_since < 0) {
                m_flat_since = m_last_t;
                m_flat_value = m_last_r;
            }
        } else {
            close_flat(std::max(m_last_t, now - std::max(dr, 0.0)));
            if (dr - dt > 0.05)
                m_events.push_back(fmt::format("jump +{:.3f}@{:.3f}", dr - dt, now - m_t0));
            else if (dr < 0)
                m_events.push_back(fmt::format("back {:.3f}@{:.3f}", dr, now - m_t0));
        }
        m_last_t = now;
        m_last_r = reported;
        if (now - m_t0 >= trace_s)
            flush();
    }
    void flush()
    {
        if (!m_active)
            return;
        m_active = false;
        if (m_flat_since >= 0 && m_last_t - m_flat_since >= min_flat_s)
            m_events.push_back(fmt::format("stall {:.3f}-(still) at {:.3f}", m_flat_since - m_t0, m_flat_value));
        std::string events;
        for (const auto& event : m_events)
            events += (events.empty() ? "" : ", ") + event;
        const auto elapsed = m_last_t - m_t0;
        console::print(fmt::format("[nocturne anchor] kind={} how={} anchor={:.3f} first={:.3f} samples={} [{}] "
                                   "after {:.2f} s clock-reported={:+.3f}",
            m_kind.empty() ? "?" : m_kind, m_how, m_anchor, m_first, m_count, events.empty() ? "no stall" : events,
            elapsed, m_anchor + elapsed - m_last_r)
                .c_str());
        m_kind.clear();
    }

private:
    void close_flat(double end)
    {
        if (m_flat_since >= 0 && end - m_flat_since >= min_flat_s)
            m_events.push_back(fmt::format("stall {:.3f}-{:.3f} ({:.3f} s) at {:.3f}", m_flat_since - m_t0,
                end - m_t0, end - m_flat_since, m_flat_value));
        m_flat_since = -1;
    }
    static constexpr double trace_s = 6.0;
    static constexpr double min_flat_s = 0.08;
    bool m_active{};
    std::string m_kind;
    const char* m_how{""};
    double m_t0{};
    double m_first{};
    double m_anchor{};
    double m_last_t{};
    double m_last_r{};
    double m_flat_since{-1};
    double m_flat_value{};
    size_t m_count{};
    std::vector<std::string> m_events;
};
AnchorTrace g_anchor_trace;
#endif

class PositionClock {
public:
    double position()
    {
        const auto api = play_control::get();
        // fb2k 原本回報的（playback_get_position 已經換成校正過的，見 now_playing_position_fix.h）
        const auto reported = position_fix::original_position();
        if (!api->is_playing() || api->is_paused()) {
            m_samples.clear();
            return reported;
        }
        const auto now = seconds_now();
        const auto sample = reported - now;
        // 差太多（漏接的跳轉之類）：比異常的 1 秒大很多才當成真的換了位置
#if defined(NOCTURNE_BUILD_DEV)
        g_anchor_trace.sample(now, reported);
#endif
        if (!m_samples.empty() && std::abs(sample - m_last_estimate) > jump_s) {
            m_samples.clear();
#if defined(NOCTURNE_BUILD_DEV)
            g_anchor_trace.set_kind("jump_s");
#endif
        }
        if (anchor_wanted()) {
            // 定錨：清掉重來後第一筆就是答案，之後只靠時鐘往前推（見 anchor_wanted）
            if (m_samples.empty()) {
                m_samples.emplace_back(now, sample);
                begin_anchor(now, reported, true);
#if defined(NOCTURNE_BUILD_DEV)
                g_anchor_trace.start(now, reported, reported, "first");
#endif
            }
            if (dac_correction_wanted())
                hold_for_dac(now, reported);
            slew(now);
            m_last_estimate = m_samples.front().second;
            return now + m_last_estimate;
        }
        m_samples.emplace_back(now, sample);
        while (m_samples.size() > 1 && now - m_samples.front().first > window_s)
            m_samples.pop_front();

        m_scratch.clear();
        for (const auto& [time, value] : m_samples)
            m_scratch.push_back(value);
        const auto nth = m_scratch.begin() + static_cast<ptrdiff_t>(m_scratch.size() / 10);
        std::nth_element(m_scratch.begin(), nth, m_scratch.end());
        m_last_estimate = *nth;
        return now + m_last_estimate;
    }
    void reset()
    {
        m_samples.clear();
        m_settle = Settle::none;
        m_hold = Hold::done;
        m_slew_remaining = 0;
#if defined(NOCTURNE_BUILD_DEV)
        g_anchor_trace.flush();
#endif
    }
    // 從指定位置重新定錨（暫停後繼續：見 StallWatch）
    void anchor_at(double position)
    {
        const auto now = seconds_now();
        m_samples.clear();
        m_samples.emplace_back(now, position - now);
        m_last_estimate = position - now;
        begin_anchor(now, position, false);
#if defined(NOCTURNE_BUILD_DEV)
        g_anchor_trace.start(now, position_fix::original_position(), position, "set");
#endif
    }
    // 定錨後照 fb2k 回報的位置校正一次（Step 9，2026-12-11）。只有 StallWatch 判定這首會晚（原生 DSD）時才呼叫：
    // fb2k 回報的位置穩定下來以後比聲音慢 dac_lag_s，各種開始方式都一樣；時鐘的錨點則看開始方式早 0.12～0.23 秒。
    // 定錨後 settle_from_s～settle_to_s 秒收「回報位置＋dac_lag_s」當目標（取第 10 百分位），時鐘照 slew_rate 慢慢收過去，不跳
    // 0.92 秒是 219 這台量的，只有這台的環境（個人版＝主環境、219／169 開發版）校正；朋友版、筆電版、公開版是別台 DAC，
    // 差距不知道，不校正（比 0.92 大的 DAC 會被調成畫面比聲音晚）。開頭等 DAC 不受影響，各版都做（2026-12-11 Step 10）
    void settle(double reported)
    {
#if !defined(NOCTURNE_DAC_LAG_MEASURED)
        (void)reported;
        return;
#else
        if (m_settle != Settle::pending || m_hold != Hold::done || m_samples.empty() || !dac_correction_wanted())
            return;
        const auto now = seconds_now();
        const auto age = now - m_settle_since;
        if (age < settle_from_s)
            return;
        m_settle_targets.push_back(reported + dac_lag_s - now);
        if (age < settle_to_s)
            return;
        m_settle = Settle::done;
        // 回報位置的異常一律是超前（往前跳、走 0.2 秒又彈回 0.19 秒），目標只會被拉高，所以取低的第 10 百分位；
        // 時鐘的錨點只會比聲音早，所以只往放慢的方向收（目標比時鐘高就不動）
        const auto low = m_settle_targets.begin() + static_cast<ptrdiff_t>(m_settle_targets.size() / 10);
        std::nth_element(m_settle_targets.begin(), low, m_settle_targets.end());
        const auto delta = *low - m_samples.front().second;
        const bool apply = delta < 0 && delta >= -settle_max_s;
        if (apply)
            m_slew_remaining = delta;
#if defined(NOCTURNE_BUILD_DEV)
        const auto [lo, hi] = std::minmax_element(m_settle_targets.begin(), m_settle_targets.end());
        console::print(fmt::format("[nocturne anchor] settle after {:.2f} s: target-clock p10={:+.3f} min={:+.3f} max={:+.3f} s "
                                   "({} samples){}",
            age, delta, *lo - m_samples.front().second, *hi - m_samples.front().second, m_settle_targets.size(),
            apply ? "" : " skipped")
                .c_str());
#endif
#endif
    }

private:
    enum class Hold { done, watching, holding };
    enum class Settle { none, pending, done };
    void begin_anchor(double now, double reported, bool watch_hold)
    {
        m_first_reported = reported;
        m_hold = watch_hold ? Hold::watching : Hold::done;
        m_settle = Settle::pending;
        m_settle_since = now;
        m_settle_targets.clear();
        m_slew_remaining = 0;
        m_last_call = now;
    }
    // 開頭等 DAC：PCM 接原生 DSD 時 DAC 切模式真的靜音約 0.9 秒，這段 fb2k 回報的位置停在第一筆附近不動（2026-12-11 實測
    // 0.86 秒）；其他開始方式最多停 0.27 秒就開始走。停超過 hold_min_s 就當成聲音還沒出來，時鐘停在第一筆，
    // 等回報的位置開始走、在那一刻重新定錨（這段畫面都是 0:00，看不出停過）
    void hold_for_dac(double now, double reported)
    {
        if (m_hold == Hold::done)
            return;
        const bool still = std::abs(reported - m_first_reported) <= hold_band_s;
        if (m_hold == Hold::watching) {
            if (!still)
                m_hold = Hold::done;
            else if (now - m_settle_since >= hold_min_s)
                m_hold = Hold::holding;
        }
        if (m_hold != Hold::holding)
            return;
        if (still) {
            m_samples.front().second = m_first_reported - now;
            return;
        }
        m_samples.front().second = reported - now;
        m_hold = Hold::done;
        m_settle_since = now;
#if defined(NOCTURNE_BUILD_DEV)
        console::print(fmt::format("[nocturne anchor] waited for DAC: started moving at {:.3f}", reported).c_str());
#endif
    }
    void slew(double now)
    {
        const auto dt = std::max(now - m_last_call, 0.0);
        m_last_call = now;
        if (m_slew_remaining == 0)
            return;
        const auto step = std::clamp(m_slew_remaining, -slew_rate * dt, slew_rate * dt);
        m_samples.front().second += step;
        m_slew_remaining -= step;
        if (std::abs(m_slew_remaining) < 1e-6)
            m_slew_remaining = 0;
    }
    static bool dac_correction_wanted();

    static constexpr double window_s = 4.0;
    static constexpr double jump_s = 2.5;
    // 219（HoloAudio、ASIO 原生 DSD）麥克風實測：fb2k 回報的位置穩定後比聲音慢 0.92 秒（扣掉 FLAC 對照組，六種開始方式
    // 0.911～0.924）；輸出緩衝 1000 ms、500 ms 量到一樣，跟緩衝無關，是這台 DAC／驅動的延遲，只能寫成量到的值
    static constexpr double dac_lag_s = 0.92;
    static constexpr double hold_band_s = 0.03;
    static constexpr double hold_min_s = 0.4;
    static constexpr double settle_from_s = 3.0;
    static constexpr double settle_to_s = 6.0;
    static constexpr double settle_max_s = 1.5;
    // 收過去的速度：時鐘最多快慢 10%（0.2 秒的誤差 2 秒收完）
    static constexpr double slew_rate = 0.1;
    Hold m_hold{Hold::done};
    Settle m_settle{Settle::none};
    double m_first_reported{};
    double m_settle_since{};
    double m_slew_remaining{};
    double m_last_call{};
    std::vector<double> m_settle_targets;
    static double seconds_now()
    {
        return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
    }
    std::deque<std::pair<double, double>> m_samples;
    std::vector<double> m_scratch;
    double m_last_estimate{};
};
PositionClock g_clock;

#if defined(NOCTURNE_BUILD_DEV)
advconfig_checkbox_factory dev_dsd_anchor("Nocturne 開發版：DSD 播放位置換歌時定錨（不跟 fb2k 回報的停頓）",
    {0x6d2b0f47, 0x1e93, 0x4c6a, {0xa5, 0x58, 0x0b, 0x7e, 0x92, 0xd1, 0x3f, 0x84}}, cui::config::advconfig_branch_columns_ui_id,
    102, true);
#endif
bool anchor_wanted()
{
#if defined(NOCTURNE_BUILD_DEV)
    return dev_dsd_anchor.get();
#else
    return true;
#endif
}

#if defined(NOCTURNE_BUILD_DEV)
advconfig_checkbox_factory dev_dsd_dac_correction(
    "Nocturne 開發版：DSD 時鐘開頭等 DAC 切模式、定錨 3 秒後照 fb2k 回報的位置校正（固定差 0.92 秒）",
    {0x3b8e61d2, 0x7c45, 0x4f19, {0x9a, 0x2e, 0x51, 0xd7, 0x0c, 0x83, 0xb6, 0x4f}}, cui::config::advconfig_branch_columns_ui_id,
    103, true);
#endif
bool PositionClock::dac_correction_wanted()
{
#if defined(NOCTURNE_BUILD_DEV)
    return dev_dsd_dac_correction.get();
#else
    return true;
#endif
}

// 進度條與時間文字什麼時候改用定錨時鐘（2026-11-30，見 stalled_track_position）。進度條、時間文字看不到 fb2k 給視覺化的資料，
// 不知道是不是原生 DSD，所以看症狀：DSD 檔（本機、網路分享都算，見 is_dsd_file）跳轉或換歌後 0.3～2 秒內，fb2k 回報的位置比時鐘落後超過 0.25 秒，就當這首會停住，
// 之後整首都用時鐘。PCM 輸出（SACD 設 PCM）回報的位置不會停，照舊用 fb2k 的。上一首停過的話下一首一開始就先用時鐘
// （不然每首前 0.3 秒紅線停住、偵測到才往前跳 0.3 秒）；跳轉後 1 秒回報的位置一直正常就改回 fb2k 的。
// 暫停、繼續不改判斷。219 錄影（2026-11-30）：停住過的這首按暫停時，fb2k 回報的位置比聲音慢約 0.9 秒，時間文字退一秒、紅線往回跳，
// 繼續後回報的位置不再停、但一直慢那麼多。所以暫停時記下時鐘的位置（給暫停中的時間文字和進度條），繼續時時鐘從那裡接著推
class StallWatch {
public:
    std::optional<double> position()
    {
        const auto api = play_control::get();
        if (!api->is_playing() || api->is_paused())
            return {};
        if (!m_track_checked) {
            m_track_checked = true;
            metadb_handle_ptr track;
            m_candidate = api->get_now_playing(track) && is_dsd_file(track);
            m_stalled = m_candidate && s_expect_stall;
            m_length = m_candidate ? track->get_length() : 0;
        }
        if (!m_candidate) {
            unpublish();
            return {};
        }

        // 時鐘每格都要問，跳轉後第一格才會定錨在跳轉目標（VU 沒開時也一樣）
        const auto clock = g_clock.position();
        const auto reported = position_fix::original_position();
        const auto now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        if (!m_armed) {
            m_armed = true;
            m_since = now;
            m_start = reported;
            m_round_stalled = false;
        }
        const auto elapsed = now - m_since;
        if (m_deciding && elapsed <= decide_s) {
            const auto lag = elapsed - (reported - m_start);
            if (elapsed >= stall_min_s && lag > stall_lag_s) {
                m_stalled = m_round_stalled = s_expect_stall = true;
            } else if (elapsed >= normal_after_s && !m_round_stalled && lag < normal_lag_s) {
                m_stalled = s_expect_stall = false;
            }
        }
        if (!m_stalled) {
            m_last_time = 0;
            unpublish();
            return {};
        }
        // 會晚的這首：定錨 3 秒後照 fb2k 回報的位置校正時鐘（見 PositionClock::settle）
        g_clock.settle(reported);
#if defined(NOCTURNE_BUILD_DEV)
        // 交還後 1 秒記一次時鐘與 fb2k 回報的位置差多少（開發版，在 219 對照「自然換歌後回報的位置慢多少」用）
        if (m_check_at > 0 && now >= m_check_at) {
            m_check_at = 0;
            console::print(fmt::format("[nocturne early] 1 s after handoff clock={:.3f} reported={:.3f}", clock, reported).c_str());
        }
#endif
        m_last_position = clock;
        m_last_time = now;
        // 歌詞等其他元件讀到的位置也用這個時鐘（2026-12-11，見 now_playing_position_fix.h）
        position_fix::publish(clock, m_length);
        m_published = true;
        return clock;
    }
    // 暫停中：停住過的這首傳回按下暫停那一刻時鐘的位置（從暫停前最後一次算的位置往後推到第一次被問的時候），其他情況傳回空。
    // 暫停的通知誰先收到不一定，所以第一次被問時才算、之後都傳回同一個值
    std::optional<double> pause_position()
    {
        if (!m_pause_position && m_stalled && m_last_time > 0) {
            const auto now = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
            m_pause_position = m_last_position + std::clamp(now - m_last_time, 0.0, 0.1);
        }
        return m_pause_position;
    }
    // 換歌、開始播、停止：重新判斷這首是不是本機 DSD
    void reset_track()
    {
        force_unpublish();
        m_track_checked = false;
        m_armed = false;
        m_deciding = true;
        m_last_time = 0;
        m_pause_position.reset();
    }
    // 提早換歌顯示交還的這首（2026-12-11，見 now_playing_early_switch.h）：畫面早就換過來了、時鐘已經從提早那一刻接著走，
    // 這首直接當成會晚，不再看 fb2k 回報的位置判斷——自然換歌後回報的位置不一定會停，只是一直慢約 1 秒，
    // 照判斷規則 1 秒後會改回 fb2k 的位置，時間文字倒退一秒（2026-12-11 量測看到的「0:01 → 0:00 → 0:01」）
    void continue_stalled(const metadb_handle_ptr& track)
    {
        force_unpublish();
        m_track_checked = true;
        m_candidate = is_dsd_file(track);
        m_stalled = m_candidate;
        m_length = m_candidate ? track->get_length() : 0;
        s_expect_stall = s_expect_stall || m_candidate;
        m_armed = true;
        m_deciding = false;
        m_last_time = 0;
        m_pause_position.reset();
#if defined(NOCTURNE_BUILD_DEV)
        m_check_at = std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count() + 1.0;
#endif
    }
    // 跳轉：重新量這一次有沒有停住（暫停中跳轉時，暫停位置改成跳轉目標，見 menu_items.cpp）
    void reset_seek()
    {
        force_unpublish();
        m_armed = false;
        m_deciding = true;
        m_last_time = 0;
        m_pause_position.reset();
    }
    // 暫停：記下時鐘的位置。繼續：時鐘從暫停的位置接著推，不定錨在 fb2k 回報的（慢了的）位置
    void on_pause(bool paused)
    {
        m_armed = false;
        m_deciding = false;
        force_unpublish();
        if (paused) {
            // 暫停中其他元件讀到的也是按下暫停那一刻時鐘的位置（fb2k 回報的慢約 0.9 秒）
            if (const auto position = pause_position()) {
                position_fix::publish_paused(*position);
                m_published = true;
            }
            return;
        }
        if (const auto resume_at = std::exchange(m_pause_position, std::nullopt))
            g_clock.anchor_at(*resume_at);
        m_last_time = 0;
    }

private:
    void unpublish()
    {
        if (m_published)
            force_unpublish();
    }
    void force_unpublish()
    {
        position_fix::clear();
        m_published = false;
    }
    static constexpr double stall_min_s = 0.3;
    static constexpr double stall_lag_s = 0.25;
    static constexpr double normal_after_s = 1.0;
    static constexpr double normal_lag_s = 0.1;
    static constexpr double decide_s = 2.0;
    static inline bool s_expect_stall{};
    bool m_track_checked{};
    bool m_candidate{};
    bool m_stalled{};
    bool m_armed{};
    bool m_deciding{true};
    bool m_round_stalled{};
    double m_since{};
    double m_start{};
    double m_last_position{};
    double m_last_time{};
    double m_length{};
    bool m_published{};
    std::optional<double> m_pause_position;
#if defined(NOCTURNE_BUILD_DEV)
    double m_check_at{};
#endif
};
StallWatch g_stall_watch;

class PositionClockReset : public play_callback_static {
public:
    unsigned get_flags() override
    {
        return flag_on_playback_starting | flag_on_playback_new_track | flag_on_playback_stop | flag_on_playback_seek
            | flag_on_playback_pause;
    }
    void on_playback_starting(play_control::t_track_command command, bool) override
    {
        g_clock.reset();
        g_stall_watch.reset_track();
#if defined(NOCTURNE_BUILD_DEV)
        m_start = fmt::format("{}(cmd {})", m_stopped ? "start" : "manual", static_cast<int>(command));
        m_stopped = false;
#else
        (void)command;
#endif
    }
    void on_playback_new_track(metadb_handle_ptr track) override
    {
        g_clock.reset();
        g_stall_watch.reset_track();
        const auto handoff = early_switch::on_new_track(track);
#if defined(NOCTURNE_BUILD_DEV)
        {
            // Step 9-1：哪種開始（自然換歌／手動換歌／從停止開始播）、上一首和這首是不是原生 DSD
            const bool dsd = is_dsd_file(track);
            const char* previous = m_start.starts_with("start") ? "none" : (m_previous_dsd ? "dsd" : "pcm");
            g_anchor_trace.set_kind(fmt::format("{} {}->{}{}", m_start.empty() ? "natural" : m_start, previous,
                dsd ? "dsd" : "pcm", handoff && handoff->matched ? " handoff" : ""));
            m_start.clear();
            m_previous_dsd = dsd;
        }
#endif
        // 畫面已經提早換成這首了：時鐘從提早那一刻接著走（不定錨在 fb2k 回報的、慢了約 1 秒的位置）
        if (handoff && handoff->matched) {
            g_clock.anchor_at(handoff->elapsed);
            g_stall_watch.continue_stalled(track);
            // 歌詞等其他元件馬上讀到校正過的位置，不等進度條下一格
            g_stall_watch.position();
        }
    }
    void on_playback_stop(play_control::t_stop_reason reason) override
    {
        g_clock.reset();
        g_stall_watch.reset_track();
#if defined(NOCTURNE_BUILD_DEV)
        if (reason != play_control::stop_reason_starting_another)
            m_stopped = true;
#else
        (void)reason;
#endif
    }
    void on_playback_seek(double time) override
    {
        g_clock.reset();
        g_stall_watch.reset_seek();
#if defined(NOCTURNE_BUILD_DEV)
        g_anchor_trace.set_kind(fmt::format("seek to {:.1f}{}", time, m_previous_dsd ? " dsd" : " pcm"));
#else
        (void)time;
#endif
    }
    void on_playback_pause(bool paused) override
    {
        g_clock.reset();
#if defined(NOCTURNE_BUILD_DEV)
        if (!paused)
            g_anchor_trace.set_kind(m_previous_dsd ? "resume dsd" : "resume pcm");
#endif
        g_stall_watch.on_pause(paused);
    }
    void on_playback_edited(metadb_handle_ptr) override {}
    void on_playback_dynamic_info(const file_info&) override {}
    void on_playback_dynamic_info_track(const file_info&) override {}
    void on_playback_time(double) override {}
    void on_volume_change(float) override {}

#if defined(NOCTURNE_BUILD_DEV)
private:
    bool m_stopped{true};
    bool m_previous_dsd{};
    std::string m_start;
#endif
};
play_callback_static_factory_t<PositionClockReset> g_position_clock_reset;

} // namespace

bool is_candidate(const metadb_handle_ptr& track)
{
    return local_path_of(track).has_value();
}

bool read(const metadb_handle_ptr& track, double end_seconds, size_t samples, audio_chunk_impl& out)
{
    const auto path = local_path_of(track);
    if (!path || samples == 0)
        return false;

    ensure_thread();
    const auto end = static_cast<int64_t>(end_seconds * output_rate);
    const auto begin = end - static_cast<int64_t>(samples);
    bool ok{};
    {
        std::scoped_lock lock(g_shared.mutex);
        g_shared.want_path = *path;
        g_shared.want_seconds = end_seconds;
        g_shared.want_tick = GetTickCount64();

        const auto available = static_cast<int64_t>(g_shared.ready.size() / 2);
        if (g_shared.ready_path == *path && begin >= g_shared.ready_start && end <= g_shared.ready_start + available) {
            out.set_data_32(g_shared.ready.data() + (begin - g_shared.ready_start) * 2, samples, 2, output_rate);
            ok = true;
        }
    }
    g_shared.wake.notify_one();
    return ok;
}

double playback_seconds()
{
    return g_clock.position() + playback_offset_s;
}

std::optional<double> stalled_track_position()
{
    return g_stall_watch.position();
}

std::optional<double> stalled_pause_position()
{
    if (!play_control::get()->is_paused())
        return {};
    return g_stall_watch.pause_position();
}

bool forced()
{
#if defined(NOCTURNE_BUILD_DEV)
    static const bool value = [] {
        pfc::string8 profile;
        if (!filesystem::g_get_native_path(core_api::get_profile_path(), profile))
            return false;
        const auto flag = mmh::to_utf16(profile.c_str()) + L"\\nocturne_dsd_force";
        return GetFileAttributesW(flag.c_str()) != INVALID_FILE_ATTRIBUTES;
    }();
    return value;
#else
    return false;
#endif
}

} // namespace cui::dsd_source
