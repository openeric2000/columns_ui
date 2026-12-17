#include "pch.h"

#include "lyric_text.h"

#include <mlang.h>

namespace local_lyrics {
namespace {

constexpr size_t max_lyric_file_size = 8 * 1024 * 1024;

std::string wide_to_utf8(const wchar_t* text, size_t length)
{
    std::string out;
    if (length == 0)
        return out;
    const int needed
        = WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), nullptr, 0, nullptr, nullptr);
    if (needed <= 0)
        return out;
    out.resize(static_cast<size_t>(needed));
    WideCharToMultiByte(CP_UTF8, 0, text, static_cast<int>(length), out.data(), needed, nullptr, nullptr);
    return out;
}

bool codepage_to_utf8(UINT codepage, const char* data, size_t size, DWORD flags, std::string& out)
{
    if (size == 0) {
        out.clear();
        return true;
    }
    const int needed = MultiByteToWideChar(codepage, flags, data, static_cast<int>(size), nullptr, 0);
    if (needed <= 0)
        return false;
    std::wstring wide(static_cast<size_t>(needed), L'\0');
    MultiByteToWideChar(codepage, flags, data, static_cast<int>(size), wide.data(), needed);
    out = wide_to_utf8(wide.data(), wide.size());
    return true;
}

bool is_valid_utf8(const char* data, size_t size)
{
    return size == 0
        || MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, data, static_cast<int>(size), nullptr, 0) > 0;
}

//! 用 Windows 內建的 MLang 猜舊編碼；猜不出來回傳 0。
UINT detect_codepage(const char* data, size_t size)
{
    const HRESULT init = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    UINT result = 0;
    {
        IMultiLanguage2* detector = nullptr;
        if (SUCCEEDED(CoCreateInstance(__uuidof(CMultiLanguage), nullptr, CLSCTX_INPROC_SERVER,
                __uuidof(IMultiLanguage2), reinterpret_cast<void**>(&detector)))) {
            DetectEncodingInfo info[4]{};
            INT count = static_cast<INT>(std::size(info));
            INT length = static_cast<INT>((std::min)(size, size_t{1024 * 1024}));
            if (SUCCEEDED(detector->DetectInputCodepage(
                    MLDETECTCP_NONE, 0, const_cast<char*>(data), &length, info, &count))
                && count > 0) {
                INT best = 0;
                for (INT i = 1; i < count; ++i) {
                    if (info[i].nConfidence > info[best].nConfidence)
                        best = i;
                }
                result = info[best].nCodePage;
            }
            detector->Release();
        }
    }
    if (SUCCEEDED(init))
        CoUninitialize();
    return result;
}

} // namespace

bool read_lyric_file(const std::wstring& path, std::string& utf8_out)
{
    const HANDLE file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
        nullptr, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return false;

    std::string bytes;
    LARGE_INTEGER size{};
    bool ok = GetFileSizeEx(file, &size) && size.QuadPart >= 0
        && static_cast<unsigned long long>(size.QuadPart) <= max_lyric_file_size;
    if (ok && size.QuadPart > 0) {
        bytes.resize(static_cast<size_t>(size.QuadPart));
        DWORD read = 0;
        ok = ReadFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &read, nullptr) != FALSE;
        bytes.resize(read);
    }
    CloseHandle(file);
    if (!ok)
        return false;

    const auto* data = bytes.data();
    const size_t n = bytes.size();

    if (n >= 3 && bytes.compare(0, 3, "\xEF\xBB\xBF") == 0) {
        utf8_out.assign(data + 3, n - 3);
        return true;
    }
    if (n >= 2 && static_cast<unsigned char>(data[0]) == 0xFF && static_cast<unsigned char>(data[1]) == 0xFE) {
        utf8_out = wide_to_utf8(reinterpret_cast<const wchar_t*>(data + 2), (n - 2) / 2);
        return true;
    }
    if (n >= 2 && static_cast<unsigned char>(data[0]) == 0xFE && static_cast<unsigned char>(data[1]) == 0xFF) {
        std::wstring wide((n - 2) / 2, L'\0');
        for (size_t i = 0; i < wide.size(); ++i) {
            const auto hi = static_cast<unsigned char>(data[2 + i * 2]);
            const auto lo = static_cast<unsigned char>(data[3 + i * 2]);
            wide[i] = static_cast<wchar_t>((hi << 8) | lo);
        }
        utf8_out = wide_to_utf8(wide.data(), wide.size());
        return true;
    }
    if (is_valid_utf8(data, n)) {
        utf8_out = std::move(bytes);
        return true;
    }

    const UINT detected = detect_codepage(data, n);
    if (detected != 0 && detected != CP_UTF8 && codepage_to_utf8(detected, data, n, MB_ERR_INVALID_CHARS, utf8_out))
        return true;
    return codepage_to_utf8(CP_ACP, data, n, 0, utf8_out);
}

} // namespace local_lyrics
