#pragma once

// 歌詞檔名索引（核心內部用，不對外）。
//
// 元件啟動後在背景列一次每個歌詞資料夾的檔名，建成「正規化後的檔名 → 檔案」的查表；
// 之後靠 Windows 的資料夾變動通知更新，網路資料夾另外每 10 分鐘重列一次。
// 這個檔只用 Win32 和 std，不碰 fb2k，記錄訊息經由建構時給的 logger 送出。

#include <chrono>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

namespace local_lyrics {

//! 檔名正規化，跟 ESLyric「本機檔案」的比對一致（2026-12-12 Step 6 在 219 用變體檔實測）：
//! 不分大小寫、忽略半形空白與 tab；檔名不允許的字元（\ / : * ? " < > |）當成 _（`*Luna` 的歌詞檔叫 `_Luna`）。
//! 其他標點、全形空白、全形括號都要相同才算（ESLyric 實測對不到 `（Live Ver．）`、`Test　Artist`、`_`／`[]` 換掉的標點）。
std::wstring normalize_name(std::wstring_view name);

//! 檔名是否是要收的歌詞檔（.lrc、.txt）；是的話把去掉副檔名的部分寫進 stem。
bool lyric_file_stem(std::wstring_view file_name, std::wstring_view& stem);

class lyric_index {
public:
    using logger_t = std::function<void(const std::wstring& message)>;

    explicit lyric_index(logger_t logger);
    ~lyric_index();
    lyric_index(const lyric_index&) = delete;
    lyric_index& operator=(const lyric_index&) = delete;

    //! 開始在背景建索引並監看。folders 照優先順序排；先解開 junction 再去重，同一個實際資料夾只建一次。
    void start(const std::vector<std::wstring>& folders);
    void stop();

    //! 用正規化後的檔名查，回傳完整路徑：資料夾照清單順序，同一個資料夾裡照 keys 的順序。
    //! 還沒列完的資料夾不算進來（不等待）。空字串的鍵略過。
    std::vector<std::wstring> lookup(const std::vector<std::wstring>& normalized_keys) const;

    //! 目前每個資料夾的狀態（給記錄與測試用）。
    struct folder_status {
        std::wstring path;
        bool scanned{};
        size_t file_count{};
    };
    std::vector<folder_status> status() const;

private:
    struct snapshot {
        std::unordered_map<std::wstring, std::vector<std::wstring>> by_key; // 正規化檔名 → 檔名（不含資料夾）
        size_t file_count{};
    };

    struct folder {
        std::wstring path; // 解開 junction 之後的實際路徑，不帶結尾反斜線
        bool network{};
        HANDLE change{INVALID_HANDLE_VALUE};
        std::shared_ptr<const snapshot> current; // 由 m_mutex 保護
        std::chrono::steady_clock::time_point next_poll{};
    };

    void run();
    void rescan(folder& f);
    void arm_watch(folder& f);
    void log(const std::wstring& message) const;

    logger_t m_logger;
    mutable std::mutex m_mutex;
    std::vector<std::unique_ptr<folder>> m_folders;
    HANDLE m_stop{};
    std::thread m_thread;
};

} // namespace local_lyrics
