#include "stdafx.h"
#include "gsi_server.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <winsock2.h>
#include <ws2tcpip.h>

using SocketType = SOCKET;
constexpr SocketType InvalidSocket = INVALID_SOCKET;
constexpr int SendFlags = 0;

static void CloseSocket(SocketType s)
{
    closesocket(s);
}

// returns >0 if readable, 0 on timeout, <0 on error
static int WaitReadable(SocketType s, int timeoutMs)
{
    WSAPOLLFD pfd{};
    pfd.fd = s;
    pfd.events = POLLRDNORM;
    return WSAPoll(&pfd, 1, timeoutMs);
}
#else
#include <arpa/inet.h>
#include <errno.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>

using SocketType = int;
constexpr SocketType InvalidSocket = -1;
#if defined(MSG_NOSIGNAL)
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0;
#endif

static void CloseSocket(SocketType s)
{
    close(s);
}

static int WaitReadable(SocketType s, int timeoutMs)
{
    pollfd pfd{};
    pfd.fd = s;
    pfd.events = POLLIN;

    int result = poll(&pfd, 1, timeoutMs);
    if (result < 0 && errno == EINTR)
    {
        return 0;
    }

    return result;
}
#endif

namespace
{

// the game only ever sends a few hundred bytes per post
constexpr size_t MaxHeaderSize = 16 * 1024;
constexpr size_t MaxBodySize = 1024 * 1024;
constexpr auto RequestTimeout = std::chrono::seconds(3);

std::string ToLower(std::string_view in)
{
    std::string out{ in };
    for (char &c : out)
    {
        if (c >= 'A' && c <= 'Z')
        {
            c = static_cast<char>(c - 'A' + 'a');
        }
    }

    return out;
}

// reads more data into buffer. returns false on timeout, error or disconnect
bool ReceiveMore(SocketType s, std::string &buffer, std::chrono::steady_clock::time_point deadline)
{
    auto now = std::chrono::steady_clock::now();
    if (now >= deadline)
    {
        return false;
    }

    int remainingMs = static_cast<int>(std::chrono::duration_cast<std::chrono::milliseconds>(deadline - now).count());
    if (WaitReadable(s, remainingMs) <= 0)
    {
        return false;
    }

    char temp[4096];
    int got = static_cast<int>(recv(s, temp, sizeof(temp), 0));
    if (got <= 0)
    {
        return false;
    }

    buffer.append(temp, got);
    return true;
}

void SendAll(SocketType s, std::string_view data)
{
    while (!data.empty())
    {
        int sent = static_cast<int>(send(s, data.data(), static_cast<int>(data.size()), SendFlags));
        if (sent <= 0)
        {
            return;
        }

        data.remove_prefix(sent);
    }
}

// decodes as much of a chunked body as is available in raw.
// returns true once the terminating zero-size chunk was seen
bool DecodeChunked(std::string_view raw, std::string &out, bool &malformed)
{
    out.clear();
    size_t pos = 0;

    for (;;)
    {
        size_t lineEnd = raw.find("\r\n", pos);
        if (lineEnd == std::string_view::npos)
        {
            return false;
        }

        std::string_view sizeLine = raw.substr(pos, lineEnd - pos);

        // ignore chunk extensions
        size_t semicolon = sizeLine.find(';');
        if (semicolon != std::string_view::npos)
        {
            sizeLine = sizeLine.substr(0, semicolon);
        }

        size_t chunkSize;
        auto result = std::from_chars(sizeLine.data(), sizeLine.data() + sizeLine.size(), chunkSize, 16);
        if (result.ec != std::errc{})
        {
            malformed = true;
            return false;
        }

        pos = lineEnd + 2;

        if (chunkSize == 0)
        {
            return true;
        }

        if (out.size() + chunkSize > MaxBodySize)
        {
            malformed = true;
            return false;
        }

        if (raw.size() < pos + chunkSize + 2)
        {
            return false;
        }

        out.append(raw.substr(pos, chunkSize));
        pos += chunkSize + 2;
    }
}

// reads one http request and returns its body. false if it was incomplete/garbage
bool ReadRequest(SocketType s, std::string &body, bool &isPost)
{
    auto deadline = std::chrono::steady_clock::now() + RequestTimeout;

    std::string buffer;
    size_t headerEnd;
    while ((headerEnd = buffer.find("\r\n\r\n")) == std::string::npos)
    {
        if (buffer.size() > MaxHeaderSize || !ReceiveMore(s, buffer, deadline))
        {
            return false;
        }
    }

    std::string headers = ToLower(std::string_view{ buffer }.substr(0, headerEnd));
    isPost = headers.starts_with("post ");

    size_t contentLength = 0;
    bool hasContentLength = false;
    bool chunked = false;
    bool expectContinue = false;

    size_t lineStart = headers.find("\r\n");
    while (lineStart != std::string::npos)
    {
        lineStart += 2;
        size_t lineEnd = headers.find("\r\n", lineStart);
        std::string_view line = std::string_view{ headers }.substr(lineStart, lineEnd == std::string::npos ? std::string::npos : lineEnd - lineStart);

        size_t colon = line.find(':');
        if (colon != std::string_view::npos)
        {
            std::string_view name = line.substr(0, colon);
            std::string_view value = line.substr(colon + 1);
            while (!value.empty() && (value.front() == ' ' || value.front() == '\t'))
            {
                value.remove_prefix(1);
            }

            if (name == "content-length")
            {
                hasContentLength = std::from_chars(value.data(), value.data() + value.size(), contentLength).ec == std::errc{};
            }
            else if (name == "transfer-encoding" && value.find("chunked") != std::string_view::npos)
            {
                chunked = true;
            }
            else if (name == "expect" && value.find("100-continue") != std::string_view::npos)
            {
                expectContinue = true;
            }
        }

        lineStart = lineEnd;
    }

    if (!isPost)
    {
        return true;
    }

    if (expectContinue)
    {
        SendAll(s, "HTTP/1.1 100 Continue\r\n\r\n");
    }

    std::string raw = buffer.substr(headerEnd + 4);

    if (chunked)
    {
        for (;;)
        {
            bool malformed = false;
            if (DecodeChunked(raw, body, malformed))
            {
                return true;
            }

            if (malformed || !ReceiveMore(s, raw, deadline))
            {
                return false;
            }
        }
    }

    if (!hasContentLength || contentLength > MaxBodySize)
    {
        return false;
    }

    while (raw.size() < contentLength)
    {
        if (!ReceiveMore(s, raw, deadline))
        {
            return false;
        }
    }

    body = raw.substr(0, contentLength);
    return true;
}

void HandleClient(SocketType client, GsiServer::Handler handler)
{
    std::string body;
    bool isPost = false;
    bool ok = ReadRequest(client, body, isPost);

    // always answer 200, the game doesn't care and will happily keep retrying otherwise
    SendAll(client, "HTTP/1.1 200 OK\r\nContent-Type: text/plain\r\nContent-Length: 0\r\nConnection: close\r\n\r\n");

    if (ok && isPost && !body.empty())
    {
        handler(body);
    }
}

void ServerThread(SocketType listener, GsiServer::Handler handler)
{
    for (;;)
    {
        int ready = WaitReadable(listener, 1000);
        if (ready == 0)
        {
            continue;
        }

        if (ready < 0)
        {
            // shouldn't happen, but don't spin if it does
            std::this_thread::sleep_for(std::chrono::milliseconds(100));
            continue;
        }

        SocketType client = accept(listener, nullptr, nullptr);
        if (client == InvalidSocket)
        {
            continue;
        }

        HandleClient(client, handler);
        CloseSocket(client);
    }
}

} // namespace

bool GsiServer::Start(uint16_t port, Handler handler)
{
#if defined(_WIN32)
    WSADATA wsaData;
    if (WSAStartup(MAKEWORD(2, 2), &wsaData) != 0)
    {
        return false;
    }
#endif

    SocketType listener = socket(AF_INET, SOCK_STREAM, 0);
    if (listener == InvalidSocket)
    {
        return false;
    }

#if !defined(_WIN32)
    // windows' SO_REUSEADDR lets other processes steal the port, so only do this elsewhere
    int one = 1;
    setsockopt(listener, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#endif

    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_port = htons(port);
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);

    if (bind(listener, reinterpret_cast<sockaddr *>(&address), sizeof(address)) != 0 || listen(listener, 4) != 0)
    {
        CloseSocket(listener);
        return false;
    }

    // detached on purpose: the process exiting is the only shutdown there is
    std::thread{ ServerThread, listener, handler }.detach();
    return true;
}
