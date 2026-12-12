#include "pch.h"

#include "lyric_index.h"

namespace local_lyrics {
namespace {

constexpr auto network_poll_interval = std::chrono::minutes(10);
constexpr auto network_retry_interval = std::chrono::minutes(1);
constexpr DWORD change_settle_ms = 300; // 連續變動（例如整批搬檔）等安靜 0.3 秒再重列

bool starts_with_ci(std::wstring_view text, std::wstring_view prefix)
{
    return text.size() >= prefix.size()
        && CompareStringOrdinal(text.data(), static_cast<int>(prefix.size()), prefix.data(),
               static_cast<int>(prefix.size()), TRUE)
        == CSTR_EQUAL;
}

std::wstring trim_trailing_slash(std::wstring path)
{
    while (path.size() > 3 && (path.back() == L'\\' || path.back() == L'/'))
        path.pop_back();
    return path;
}

//! 解開 junction／符號連結，回傳實際路徑；打不開就照原樣（之後列檔時會記錄失敗）。
std::wstring resolve_folder(const std::wstring& path)
{
    const HANDLE handle = CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS,
        nullptr);
    if (handle == INVALID_HANDLE_VALUE)
        return trim_trailing_slash(path);

    std::wstring result;
    const DWORD needed = GetFinalPathNameByHandleW(handle, nullptr, 0, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
    if (needed > 0) {
        result.resize(needed);
        const DWORD written
            = GetFinalPathNameByHandleW(handle, result.data(), needed, FILE_NAME_NORMALIZED | VOLUME_NAME_DOS);
        result.resize(written < needed ? written : 0);
    }
    CloseHandle(handle);

    if (result.empty())
        return trim_trailing_slash(path);
    if (starts_with_ci(result, L"\\\\?\\UNC\\"))
        result = L"\\\\" + result.substr(8);
    else if (starts_with_ci(result, L"\\\\?\\"))
        result = result.substr(4);
    return trim_trailing_slash(result);
}

bool is_network_path(const std::wstring& path)
{
    if (path.size() >= 2 && path[0] == L'\\' && path[1] == L'\\')
        return true;
    if (path.size() >= 2 && path[1] == L':') {
        const wchar_t root[] = {path[0], L':', L'\\', 0};
        return GetDriveTypeW(root) == DRIVE_REMOTE;
    }
    return false;
}

std::wstring lower_copy(std::wstring text)
{
    if (!text.empty())
        CharLowerBuffW(text.data(), static_cast<DWORD>(text.size()));
    return text;
}

} // namespace

std::wstring normalize_name(std::wstring_view name)
{
    std::wstring out;
    out.reserve(name.size());
    for (const wchar_t c : name) {
        switch (c) {
        case L' ':
        case L'\t':
            break;
        case L'\\':
        case L'/':
        case L':':
        case L'*':
        case L'?':
        case L'"':
        case L'<':
        case L'>':
        case L'|':
            out.push_back(L'_');
            break;
        default:
            out.push_back(c);
        }
    }
    return lower_copy(std::move(out));
}

bool lyric_file_stem(std::wstring_view file_name, std::wstring_view& stem)
{
    const auto dot = file_name.rfind(L'.');
    if (dot == std::wstring_view::npos || dot == 0)
        return false;

    const auto ext = file_name.substr(dot + 1);
    const auto is_ext = [&](std::wstring_view wanted) {
        return CompareStringOrdinal(ext.data(), static_cast<int>(ext.size()), wanted.data(),
                   static_cast<int>(wanted.size()), TRUE)
            == CSTR_EQUAL;
    };
    if (!is_ext(L"lrc") && !is_ext(L"txt"))
        return false;

    stem = file_name.substr(0, dot);
    return true;
}

lyric_index::lyric_index(logger_t logger) : m_logger(std::move(logger)) {}

lyric_index::~lyric_index()
{
    stop();
}

void lyric_index::start(const std::vector<std::wstring>& folders)
{
    stop();

    std::vector<std::wstring> seen;
    for (const auto& raw : folders) {
        if (raw.empty())
            continue;
        auto resolved = resolve_folder(raw);
        const auto key = lower_copy(resolved);
        if (std::find(seen.begin(), seen.end(), key) != seen.end()) {
            log(L"skip duplicate folder: " + raw + L" (= " + resolved + L")");
            continue;
        }
        seen.push_back(key);

        auto entry = std::make_unique<folder>();
        entry->path = std::move(resolved);
        entry->network = is_network_path(entry->path);
        m_folders.push_back(std::move(entry));
    }

    m_stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    m_thread = std::thread([this] { run(); });
}

void lyric_index::stop()
{
    if (m_thread.joinable()) {
        SetEvent(m_stop);
        m_thread.join();
    }
    if (m_stop) {
        CloseHandle(m_stop);
        m_stop = nullptr;
    }
    for (auto& f : m_folders) {
        if (f->change != INVALID_HANDLE_VALUE)
            FindCloseChangeNotification(f->change);
    }
    std::scoped_lock lock(m_mutex);
    m_folders.clear();
}

std::vector<std::wstring> lyric_index::lookup(const std::vector<std::wstring>& normalized_keys) const
{
    std::vector<std::wstring> result;
    std::scoped_lock lock(m_mutex);
    for (const auto& f : m_folders) {
        if (!f->current)
            continue;
        for (const auto& key : normalized_keys) {
            if (key.empty())
                continue;
            const auto it = f->current->by_key.find(key);
            if (it == f->current->by_key.end())
                continue;
            for (const auto& name : it->second)
                result.push_back(f->path + L'\\' + name);
        }
    }
    return result;
}

std::vector<lyric_index::folder_status> lyric_index::status() const
{
    std::vector<folder_status> result;
    std::scoped_lock lock(m_mutex);
    for (const auto& f : m_folders)
        result.push_back({f->path, f->current != nullptr, f->current ? f->current->file_count : 0});
    return result;
}

void lyric_index::log(const std::wstring& message) const
{
    if (m_logger)
        m_logger(message);
}

void lyric_index::arm_watch(folder& f)
{
    if (f.change != INVALID_HANDLE_VALUE)
        return;
    // 只看檔名變動（新增、改名、刪除）；內容變了索引不用動，查到時才讀檔
    f.change = FindFirstChangeNotificationW(f.path.c_str(), FALSE, FILE_NOTIFY_CHANGE_FILE_NAME);
    if (f.change == INVALID_HANDLE_VALUE && !f.network)
        log(L"cannot watch folder (error " + std::to_wstring(GetLastError()) + L"): " + f.path);
}

void lyric_index::rescan(folder& f)
{
    const auto started = std::chrono::steady_clock::now();
    auto next = std::make_shared<snapshot>();

    WIN32_FIND_DATAW data{};
    const auto pattern = f.path + L"\\*";
    const HANDLE find = FindFirstFileExW(
        pattern.c_str(), FindExInfoBasic, &data, FindExSearchNameMatch, nullptr, FIND_FIRST_EX_LARGE_FETCH);

    if (find == INVALID_HANDLE_VALUE) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) {
            // 列不到（資料夾不存在、網路斷線）：保留上一次的結果，網路資料夾 1 分鐘後再試
            log(L"cannot list folder (error " + std::to_wstring(error) + L"): " + f.path);
            if (f.network)
                f.next_poll = std::chrono::steady_clock::now() + network_retry_interval;
            return;
        }
    } else {
        do {
            if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
                continue;
            std::wstring_view stem;
            if (!lyric_file_stem(data.cFileName, stem))
                continue;
            auto key = normalize_name(stem);
            if (key.empty())
                continue;
            next->by_key[std::move(key)].emplace_back(data.cFileName);
            ++next->file_count;
        } while (FindNextFileW(find, &data));
        FindClose(find);
    }

    const auto elapsed
        = std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - started).count();
    const size_t count = next->file_count;
    {
        std::scoped_lock lock(m_mutex);
        f.current = std::move(next);
    }
    if (f.network)
        f.next_poll = std::chrono::steady_clock::now() + network_poll_interval;

    log(L"indexed " + std::to_wstring(count) + L" lyric files in " + std::to_wstring(elapsed) + L" ms: " + f.path);
}

void lyric_index::run()
{
    for (auto& f : m_folders) {
        if (WaitForSingleObject(m_stop, 0) == WAIT_OBJECT_0)
            return;
        arm_watch(*f); // 先開監看再列檔，列檔期間的變動不會漏掉
        rescan(*f);
    }

    for (;;) {
        std::vector<HANDLE> handles{m_stop};
        std::vector<folder*> owners{nullptr};
        bool any_network = false;
        auto next_poll = std::chrono::steady_clock::time_point::max();
        for (auto& f : m_folders) {
            if (f->change != INVALID_HANDLE_VALUE && handles.size() < MAXIMUM_WAIT_OBJECTS) {
                handles.push_back(f->change);
                owners.push_back(f.get());
            }
            if (f->network) {
                any_network = true;
                next_poll = (std::min)(next_poll, f->next_poll);
            }
        }

        DWORD timeout = INFINITE;
        if (any_network) {
            const auto now = std::chrono::steady_clock::now();
            const auto wait
                = next_poll <= now ? 0 : std::chrono::duration_cast<std::chrono::milliseconds>(next_poll - now).count();
            timeout = static_cast<DWORD>((std::min<long long>)(wait, 24LL * 60 * 60 * 1000));
        }

        const DWORD result = WaitForMultipleObjects(static_cast<DWORD>(handles.size()), handles.data(), FALSE, timeout);
        if (result == WAIT_OBJECT_0)
            return;

        if (result > WAIT_OBJECT_0 && result < WAIT_OBJECT_0 + handles.size()) {
            folder& f = *owners[result - WAIT_OBJECT_0];
            // 等變動停下來：每次有新變動就重新開始計 0.3 秒
            for (;;) {
                if (!FindNextChangeNotification(f.change)) {
                    FindCloseChangeNotification(f.change);
                    f.change = INVALID_HANDLE_VALUE;
                    break;
                }
                const HANDLE pair[] = {m_stop, f.change};
                const DWORD settle = WaitForMultipleObjects(2, pair, FALSE, change_settle_ms);
                if (settle == WAIT_OBJECT_0)
                    return;
                if (settle != WAIT_OBJECT_0 + 1)
                    break;
            }
            rescan(f);
            arm_watch(f); // 上面重新開監看失敗時（例如資料夾被刪掉又建回來）再試一次
            continue;
        }

        if (result == WAIT_TIMEOUT) {
            const auto now = std::chrono::steady_clock::now();
            for (auto& f : m_folders) {
                if (f->network && f->next_poll <= now) {
                    arm_watch(*f);
                    rescan(*f);
                }
            }
            continue;
        }

        // WAIT_FAILED：不該發生，避免空轉，等 1 秒或停止
        log(L"wait failed (error " + std::to_wstring(GetLastError()) + L")");
        if (WaitForSingleObject(m_stop, 1000) == WAIT_OBJECT_0)
            return;
    }
}

} // namespace local_lyrics
