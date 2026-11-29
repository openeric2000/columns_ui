#include "pch.h"

#include <filesystem>
#include <fstream>
#include <mutex>
#include <thread>

// 自編版新增（2026-11-27）：朋友版、筆電版的程式自動更新，fb2k 裡的提示。
// 計畫書：維護者工作區 docs\計畫書\朋友版程式自動更新計畫書.md（Step 5）
//
// - fb2k 一打開（initquit::on_init），foobar2000.exe 旁邊有 update\launch.ps1（朋友版、筆電版的啟動器）才做事：
//   在背景、不開視窗地叫 launch.ps1 -CheckApp。啟動器到主電腦看有沒有新版，有就下載 EXE、比對雜湊，
//   對了才寫「有新版」記號 update\app-pending.txt（UTF-8，一行一個「欄位=值」：release、label、note 可以多行）。
//   使用者 11/27：只在打開 fb2k 時檢查，不做每小時檢查
// - 這邊每 3 秒看一次記號：記號的 release 比 profile\nocturne-update.json（安裝程式寫的）的 release 新，
//   而且這次開著的期間還沒問過，就跳 Windows 標準對話框〔現在更新〕〔下次再說〕。之前就下載好的版本幾秒內就問；
//   這次才開始下載的，下載完記號出現時再問。啟動器結束後再看一次就停，最多看 60 分鐘（下載慢）
// - 按「現在更新」：叫 launch.ps1 -UpdateApp -WaitPid <這個行程>（等 fb2k 關掉 → 系統管理員身分跑安裝程式 → 重開 fb2k），
//   然後 fb2k 正常關閉（跟選單的結束一樣，設定、播放清單都會存）。按「下次再說」或關掉對話框：這次開著的期間不再問
// - 主環境（foobar2000.exe 旁邊沒有 update\）、219、169 什麼都不做；公開版（NOCTURNE_PUBLIC_BUILD）整個模組不編進去
// - 2026-11-29 加 request_send_plays()（計畫書 docs\計畫書\筆電聆聽紀錄即時同步計畫書.md Step 2）：聆聽紀錄每寫一筆就叫
//   launch.ps1 -SendPlays，筆電聽完一首幾秒內就送到主電腦。只有筆電版的 config.json 有送紀錄的設定，朋友版的啟動器什麼都不做

#ifndef NOCTURNE_PUBLIC_BUILD

namespace cui::app_update {

namespace {

constexpr UINT check_interval_ms = 3000;
constexpr int max_ticks = 60 * 60 * 1000 / check_interval_ms;   // 最多看 60 分鐘
constexpr int button_update = 100;
constexpr int button_later = 101;

UINT_PTR g_timer{};
int g_ticks{};
bool g_asked{};
HANDLE g_check_process{};   // launch.ps1 -CheckApp；結束後再看一次記號就停

std::filesystem::path fb2k_dir()
{
    std::wstring buffer(32768, L'\0');
    const auto length = GetModuleFileNameW(nullptr, buffer.data(), static_cast<DWORD>(buffer.size()));
    buffer.resize(length);
    return std::filesystem::path(buffer).parent_path();
}

std::filesystem::path launcher_path()
{
    return fb2k_dir() / L"update" / L"launch.ps1";
}

std::string read_utf8(const std::filesystem::path& path)
{
    std::ifstream stream(path, std::ios::binary);
    if (!stream)
        return {};
    std::string text((std::istreambuf_iterator<char>(stream)), std::istreambuf_iterator<char>());
    if (text.starts_with("\xEF\xBB\xBF"))
        text.erase(0, 3);
    return text;
}

// profile\nocturne-update.json 的 "release"（安裝程式寫的，只有英數字和 -）；沒有這個檔或欄位就是空的（＝比任何新版都舊）
std::string installed_release()
{
    const auto text = read_utf8(fb2k_dir() / L"profile" / L"nocturne-update.json");
    const auto key = text.find("\"release\"");
    if (key == std::string::npos)
        return {};
    const auto open = text.find('"', text.find(':', key));
    const auto close = open == std::string::npos ? open : text.find('"', open + 1);
    if (open == std::string::npos || close == std::string::npos)
        return {};
    return text.substr(open + 1, close - open - 1);
}

struct Pending {
    std::string release;
    std::string label;
    std::vector<std::string> notes;
};

std::optional<Pending> read_pending()
{
    const auto text = read_utf8(fb2k_dir() / L"update" / L"app-pending.txt");
    if (text.empty())
        return {};
    Pending pending;
    std::string_view rest(text);
    while (!rest.empty()) {
        const auto end = rest.find('\n');
        auto line = rest.substr(0, end);
        rest = end == std::string_view::npos ? std::string_view{} : rest.substr(end + 1);
        if (line.ends_with('\r'))
            line.remove_suffix(1);
        const auto eq = line.find('=');
        if (eq == std::string_view::npos)
            continue;
        const auto key = line.substr(0, eq);
        const auto value = std::string(line.substr(eq + 1));
        if (key == "release")
            pending.release = value;
        else if (key == "label")
            pending.label = value;
        else if (key == "note" && !value.empty())
            pending.notes.push_back(value);
    }
    if (pending.release.empty())
        return {};
    return pending;
}

// 在背景、不開視窗地跑 launch.ps1；傳回行程 handle（呼叫端要關），失敗傳回 nullptr
HANDLE run_launcher(const std::wstring& arguments)
{
    std::wstring windows(MAX_PATH, L'\0');
    windows.resize(GetWindowsDirectoryW(windows.data(), MAX_PATH));
    const auto powershell = std::filesystem::path(windows) / L"System32" / L"WindowsPowerShell" / L"v1.0" / L"powershell.exe";
    std::wstring command = L"\"" + powershell.wstring() + L"\" -NoProfile -ExecutionPolicy Bypass -WindowStyle Hidden -File \""
        + launcher_path().wstring() + L"\" " + arguments;
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    const auto dir = fb2k_dir().wstring();
    if (!CreateProcessW(nullptr, command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW, nullptr, dir.c_str(), &startup, &process))
        return nullptr;
    CloseHandle(process.hThread);
    return process.hProcess;
}

void stop_timer()
{
    if (g_timer) {
        KillTimer(nullptr, g_timer);
        g_timer = 0;
    }
    if (g_check_process) {
        CloseHandle(g_check_process);
        g_check_process = nullptr;
    }
}

void ask(const Pending& pending)
{
    const auto label = mmh::to_utf16(pending.label.empty() ? pending.release : pending.label);
    const auto instruction = L"有新版本：" + label;
    std::wstring content;
    for (const auto& note : pending.notes)
        content += L"・" + mmh::to_utf16(note) + L"\n";
    if (!content.empty())
        content += L"\n";
    content += L"更新時 foobar2000 會先關掉，好了會自己重開。";

    const TASKDIALOG_BUTTON buttons[] = {{button_update, L"現在更新"}, {button_later, L"下次再說"}};
    TASKDIALOGCONFIG config{sizeof(config)};
    config.hwndParent = core_api::get_main_window();
    config.dwFlags = TDF_ALLOW_DIALOG_CANCELLATION | TDF_POSITION_RELATIVE_TO_WINDOW;
    config.pszWindowTitle = L"foobar2000 更新";
    config.pszMainIcon = TD_INFORMATION_ICON;
    config.pszMainInstruction = instruction.c_str();
    config.pszContent = content.c_str();
    config.cButtons = static_cast<UINT>(std::size(buttons));
    config.pButtons = buttons;
    config.nDefaultButton = button_update;
    int pressed = 0;
    if (FAILED(TaskDialogIndirect(&config, &pressed, nullptr, nullptr)) || pressed != button_update)
        return;

    const auto handle = run_launcher(L"-UpdateApp -WaitPid " + std::to_wstring(GetCurrentProcessId()));
    if (!handle) {
        popup_message_v2::g_show(core_api::get_main_window(), "沒辦法啟動更新程式，這次先不更新。", "foobar2000 更新");
        return;
    }
    CloseHandle(handle);
    // 對話框關掉之後再結束，跟選單的「結束」一樣會存設定與播放清單
    fb2k::inMainThread([] { standard_commands::main_exit(); });
}

void CALLBACK on_tick(HWND, UINT, UINT_PTR, DWORD)
{
    ++g_ticks;
    const bool checker_done = !g_check_process || WaitForSingleObject(g_check_process, 0) == WAIT_OBJECT_0;
    if (!g_asked) {
        if (const auto pending = read_pending(); pending && pending->release > installed_release()) {
            g_asked = true;
            stop_timer();
            ask(*pending);
            return;
        }
    }
    if (g_asked || checker_done || g_ticks >= max_ticks)
        stop_timer();
}

class AppUpdateInitQuit : public initquit {
public:
    void on_init() override
    {
        std::error_code error;
        if (!std::filesystem::exists(launcher_path(), error))
            return;
        g_check_process = run_launcher(L"-CheckApp");
        g_timer = SetTimer(nullptr, 0, check_interval_ms, on_tick);
    }
    void on_quit() override { stop_timer(); }
};

initquit_factory_t<AppUpdateInitQuit> app_update_initquit;

std::mutex g_send_mutex;
bool g_send_running{};   // 有一個 -SendPlays 在跑（受 g_send_mutex 保護）
bool g_send_again{};     // 跑的期間又寫了新的一筆：跑完再送一次（受 g_send_mutex 保護）

} // namespace

void request_send_plays()
{
    std::error_code error;
    if (!std::filesystem::exists(launcher_path(), error))
        return;
    {
        std::scoped_lock lock(g_send_mutex);
        // 連續切歌時不同時開好幾個 PowerShell：正在送就記下來，送完再送一次
        if (g_send_running) {
            g_send_again = true;
            return;
        }
        g_send_running = true;
    }
    std::thread([] {
        for (;;) {
            if (const auto handle = run_launcher(L"-SendPlays")) {
                // 啟動器自己有逾時；這裡最多等 5 分鐘，等不到也照樣往下（不會卡住之後的送出）
                WaitForSingleObject(handle, 5 * 60 * 1000);
                CloseHandle(handle);
            }
            std::scoped_lock lock(g_send_mutex);
            if (!g_send_again) {
                g_send_running = false;
                return;
            }
            g_send_again = false;
        }
    }).detach();
}

} // namespace cui::app_update

#endif // NOCTURNE_PUBLIC_BUILD
