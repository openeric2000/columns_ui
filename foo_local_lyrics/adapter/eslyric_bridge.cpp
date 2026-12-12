#include "pch.h"

#include <winsock2.h>
#include <ws2tcpip.h>

#include <atomic>
#include <thread>

#include "../core/lyric_library.h"

// ESLyric 轉接。
// ESLyric 的來源腳本沒有讀檔能力，只能用 request 問本機服務，所以這一層在 fb2k 行程裡開一個
// 只綁 127.0.0.1 的小服務：收腳本送來的路徑、子曲目、標題等，轉給核心，把結果包成腳本要的格式。
// 對應的來源腳本是 adapter\local_lyrics.js（放進 profile\eslyric-data\scripts\searcher\）。
//
// 規則：
// - 只透過 core\lyric_library.h 的介面叫核心，不碰核心的實作細節。
// - ESLyric 特有的處理（回傳格式、isLocal 這類欄位）放這一層或腳本，不放進核心。
//
// 協定（2026-12-12）：
//   POST http://127.0.0.1:47361/lyrics
//   body：path=<rawPath>&subsong=<n>&title=…&artist=…&album=…&stitle=…&sartist=…（application/x-www-form-urlencoded，UTF-8）
//   title／artist／album 是原始標籤；stitle／sartist 是 ESLyric 照「搜尋設定」整理過的搜尋欄位（例如去掉括號），
//   ESLyric 內建本機來源會拿它多比「演出者 - 標題」「標題」（2026-12-12 Step 6 實測），所以轉給核心的 alt_title／alt_artist。
//   回應：{"results":[{"path":"…","text":"…"}]}，非 ASCII 字一律寫成 \uXXXX，不受 ESLyric 解讀回應的編碼影響。
// 連接埠被佔用時在 Console 寫一行，只有轉接不作用，核心照常；腳本連不上會照 Step 1 的結果快速放棄。

namespace local_lyrics {
namespace {

constexpr unsigned short bridge_port = 47361;
constexpr size_t max_request_size = 64 * 1024;
constexpr DWORD socket_timeout_ms = 3000;

void log_line(const char* message)
{
    pfc::string8 text("Local Lyrics: ");
    text += message;
    console::print(text);
}

int hex_value(char c)
{
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::string url_decode(std::string_view text)
{
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        const char c = text[i];
        if (c == '+') {
            out.push_back(' ');
        } else if (c == '%' && i + 2 < text.size() &&hex_value(text[i + 1]) >= 0 && hex_value(text[i + 2]) >= 0) {
            out.push_back(static_cast<char>(hex_value(text[i + 1]) * 16 + hex_value(text[i + 2])));
            i += 2;
        } else {
            out.push_back(c);
        }
    }
    return out;
}

struct query {
    std::string path;
    t_uint32 subsong{};
    std::string title;
    std::string artist;
    std::string album;
    std::string search_title;
    std::string search_artist;
};

query parse_form(std::string_view body)
{
    query q;
    size_t start = 0;
    while (start <= body.size()) {
        auto end = body.find('&', start);
        if (end == std::string_view::npos)
            end = body.size();
        const auto pair = body.substr(start, end - start);
        start = end + 1;

        const auto eq = pair.find('=');
        if (eq == std::string_view::npos)
            continue;
        const auto key = pair.substr(0, eq);
        auto value = url_decode(pair.substr(eq + 1));
        if (key == "path")
            q.path = std::move(value);
        else if (key == "subsong")
            q.subsong = static_cast<t_uint32>(strtoul(value.c_str(), nullptr, 10));
        else if (key == "title")
            q.title = std::move(value);
        else if (key == "artist")
            q.artist = std::move(value);
        else if (key == "album")
            q.album = std::move(value);
        else if (key == "stitle")
            q.search_title = std::move(value);
        else if (key == "sartist")
            q.search_artist = std::move(value);
    }
    return q;
}

//! JSON 字串：非 ASCII 一律 \uXXXX（UTF-16，超出 BMP 用代理對）。
void append_json_string(std::string& out, const char* utf8)
{
    out.push_back('"');
    const pfc::stringcvt::string_wide_from_utf8 wide(utf8);
    char buf[8];
    for (const wchar_t* p = wide.get_ptr(); *p; ++p) {
        const wchar_t c = *p;
        switch (c) {
        case L'"':
            out += "\\\"";
            break;
        case L'\\':
            out += "\\\\";
            break;
        case L'\n':
            out += "\\n";
            break;
        case L'\r':
            out += "\\r";
            break;
        case L'\t':
            out += "\\t";
            break;
        default:
            if (c >= 0x20 && c < 0x7f) {
                out.push_back(static_cast<char>(c));
            } else {
                snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned>(c));
                out += buf;
            }
        }
    }
    out.push_back('"');
}

std::string results_to_json(const lyric_results::ptr& results)
{
    std::string json = "{\"results\":[";
    const size_t count = results.is_valid() ? results->count() : 0;
    for (size_t i = 0; i < count; ++i) {
        if (i)
            json.push_back(',');
        json += "{\"path\":";
        append_json_string(json, results->path(i));
        json += ",\"text\":";
        append_json_string(json, results->text(i));
        json.push_back('}');
    }
    json += "]}";
    return json;
}

lyric_results::ptr run_query(const lyric_library::ptr& library, const query& q)
{
    abort_callback_dummy abort;
    if (!q.path.empty()) {
        // 用路徑和子曲目找到那首歌，交給核心走範本（核心自己拿標籤：快取沒有就讀檔）。
        // 2026-12-12 Step 6 前的寫法是「快取裡有標籤才走曲目」，不在媒體庫的歌會掉到後備入口，
        // 歌曲所在資料夾和 %filename% 那幾條範本都沒查到。
        metadb_handle_ptr track;
        metadb::get()->handle_create(track, make_playable_location(q.path.c_str(), q.subsong));
        if (track.is_valid())
            return library->find_for_track(track, q.search_title.c_str(), q.search_artist.c_str(), abort);
    }
    return library->find_by_tags(q.title.c_str(), q.artist.c_str(), q.album.c_str(), abort);
}

void send_all(SOCKET s, const std::string& data)
{
    size_t sent = 0;
    while (sent < data.size()) {
        const int n = send(s, data.data() + sent, static_cast<int>(data.size() - sent), 0);
        if (n <= 0)
            return;
        sent += static_cast<size_t>(n);
    }
}

void reply(SOCKET s, const char* status, const std::string& body)
{
    std::string response = "HTTP/1.1 ";
    response += status;
    response += "\r\nContent-Type: application/json; charset=utf-8\r\nContent-Length: ";
    response += std::to_string(body.size());
    response += "\r\nConnection: close\r\n\r\n";
    response += body;
    send_all(s, response);
}

void handle_connection(SOCKET s, const lyric_library::ptr& library)
{
    setsockopt(s, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&socket_timeout_ms), sizeof(socket_timeout_ms));
    setsockopt(s, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&socket_timeout_ms), sizeof(socket_timeout_ms));

    std::string request;
    size_t header_end = std::string::npos;
    size_t content_length = 0;
    char buf[4096];
    for (;;) {
        if (header_end != std::string::npos && request.size() >= header_end + 4 + content_length)
            break;
        const int n = recv(s, buf, sizeof(buf), 0);
        if (n <= 0)
            return;
        request.append(buf, static_cast<size_t>(n));
        if (request.size() > max_request_size) {
            reply(s, "413 Payload Too Large", "{}");
            return;
        }
        if (header_end == std::string::npos) {
            header_end = request.find("\r\n\r\n");
            if (header_end != std::string::npos) {
                auto headers = request.substr(0, header_end);
                for (auto& c : headers)
                    c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
                const auto pos = headers.find("content-length:");
                if (pos != std::string::npos)
                    content_length = strtoul(headers.c_str() + pos + 15, nullptr, 10);
            }
        }
    }

    if (request.compare(0, 13, "POST /lyrics ") != 0) {
        reply(s, "404 Not Found", "{}");
        return;
    }

    const auto body = std::string_view(request).substr(header_end + 4, content_length);
    try {
        reply(s, "200 OK", results_to_json(run_query(library, parse_form(body))));
    } catch (const std::exception& e) {
        pfc::string8 message("query failed: ");
        message += e.what();
        log_line(message);
        reply(s, "500 Internal Server Error", "{\"results\":[]}");
    }
}

class eslyric_bridge : public initquit {
public:
    void on_init() override
    {
        m_library = lyric_library::tryGet();
        if (m_library.is_empty()) {
            log_line("lyric library core is not available; ESLyric bridge disabled.");
            return;
        }

        WSADATA wsa{};
        if (WSAStartup(MAKEWORD(2, 2), &wsa) != 0) {
            log_line("WSAStartup failed; ESLyric bridge disabled.");
            return;
        }
        m_wsa = true;

        m_listener = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
        if (m_listener == INVALID_SOCKET) {
            log_line("cannot create socket; ESLyric bridge disabled.");
            return;
        }
        // 不讓別的程式搶同一個連接埠（只綁本機位址也一樣）
        BOOL exclusive = TRUE;
        setsockopt(m_listener, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive),
            sizeof(exclusive));

        sockaddr_in addr{};
        addr.sin_family = AF_INET;
        addr.sin_port = htons(bridge_port);
        addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        if (bind(m_listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)) != 0
            || listen(m_listener, 8) != 0) {
            pfc::string8 message;
            message << "port 127.0.0.1:" << bridge_port << " is not available (error " << WSAGetLastError()
                    << "); ESLyric bridge disabled, lyric library core still works.";
            log_line(message);
            closesocket(m_listener);
            m_listener = INVALID_SOCKET;
            return;
        }

        m_thread = std::thread([this] { serve(); });
        pfc::string8 message;
        message << "ESLyric bridge listening on 127.0.0.1:" << bridge_port;
        log_line(message);
    }

    void on_quit() override
    {
        m_stopping = true;
        if (m_listener != INVALID_SOCKET) {
            closesocket(m_listener); // 讓 accept 回來
            m_listener = INVALID_SOCKET;
        }
        if (m_thread.joinable())
            m_thread.join();
        if (m_wsa) {
            WSACleanup();
            m_wsa = false;
        }
        m_library.release();
    }

private:
    void serve()
    {
        const SOCKET listener = m_listener;
        while (!m_stopping) {
            const SOCKET client = accept(listener, nullptr, nullptr);
            if (client == INVALID_SOCKET)
                break;
            // ESLyric 的來源一個接一個跑，查詢只要幾毫秒，依序處理就夠
            handle_connection(client, m_library);
            shutdown(client, SD_SEND);
            closesocket(client);
        }
    }

    lyric_library::ptr m_library;
    bool m_wsa{};
    SOCKET m_listener{INVALID_SOCKET};
    std::atomic<bool> m_stopping{};
    std::thread m_thread;
};

FB2K_SERVICE_FACTORY(eslyric_bridge);

} // namespace
} // namespace local_lyrics
