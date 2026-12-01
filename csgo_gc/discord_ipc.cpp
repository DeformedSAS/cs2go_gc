#include "stdafx.h"
#include "discord_ipc.h"
#include "json_mini.h"

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#else
#include <errno.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

// frame opcodes
enum : uint32_t
{
    OpHandshake = 0,
    OpFrame = 1,
    OpClose = 2,
    OpPing = 3,
    OpPong = 4
};

// discord's ipc frames are tiny, anything big means we're out of sync
constexpr uint32_t MaxPayloadSize = 64 * 1024;

#if !defined(_WIN32)
#if defined(MSG_NOSIGNAL)
constexpr int SendFlags = MSG_NOSIGNAL;
#else
constexpr int SendFlags = 0; // macos uses SO_NOSIGPIPE instead
#endif
#endif

static uint32_t CurrentProcessId()
{
#if defined(_WIN32)
    return GetCurrentProcessId();
#else
    return static_cast<uint32_t>(getpid());
#endif
}

DiscordIpc::~DiscordIpc()
{
    Close();
}

bool DiscordIpc::Connect(const std::string &appId)
{
    Close();

    if (!OpenTransport())
    {
        return false;
    }

    std::string handshake = std::format("{{\"v\":1,\"client_id\":\"{}\"}}", JsonEscape(appId));
    if (!WriteFrame(OpHandshake, handshake))
    {
        CloseTransport();
        return false;
    }

    // wait for the READY dispatch. anything else (close frame, error) means no
    uint32_t opcode = UINT32_MAX;
    std::string payload;
    if (ReadFrame(opcode, payload, 3000) != 1 || opcode != OpFrame)
    {
        if (opcode == OpClose)
        {
            Platform::Print("Discord RPC: handshake rejected: {}\n", payload);
        }

        CloseTransport();
        return false;
    }

    JsonValue root;
    if (!JsonParser::Parse(payload, root))
    {
        CloseTransport();
        return false;
    }

    const JsonValue *evt = root.Get("evt");
    if (!evt || evt->AsString() != "READY")
    {
        Platform::Print("Discord RPC: unexpected handshake reply: {}\n", payload);
        CloseTransport();
        return false;
    }

    m_connected = true;
    return true;
}

void DiscordIpc::Close()
{
    if (m_connected)
    {
        // be polite, but don't care if it fails
        WriteFrame(OpClose, "{}");
    }

    CloseTransport();
    m_connected = false;
}

bool DiscordIpc::SetActivity(const std::string &activityJson)
{
    if (!m_connected)
    {
        return false;
    }

    std::string args = std::format("\"pid\":{}", CurrentProcessId());
    if (!activityJson.empty())
    {
        args += ",\"activity\":";
        args += activityJson;
    }

    std::string payload = std::format("{{\"cmd\":\"SET_ACTIVITY\",\"args\":{{{}}},\"nonce\":\"{}\"}}", args, m_nonce++);

    if (!WriteFrame(OpFrame, payload))
    {
        Close();
        return false;
    }

    Poll();
    return m_connected;
}

void DiscordIpc::Poll()
{
    while (m_connected)
    {
        uint32_t opcode;
        std::string payload;
        int result = ReadFrame(opcode, payload, 0);
        if (result == 0)
        {
            return;
        }

        if (result < 0 || !HandleFrame(opcode, payload))
        {
            CloseTransport();
            m_connected = false;
            return;
        }
    }
}

bool DiscordIpc::HandleFrame(uint32_t opcode, const std::string &payload)
{
    switch (opcode)
    {
    case OpPing:
        return WriteFrame(OpPong, payload);

    case OpClose:
        return false;

    case OpFrame:
    {
        JsonValue root;
        if (JsonParser::Parse(payload, root))
        {
            const JsonValue *evt = root.Get("evt");
            if (evt && evt->AsString() == "ERROR")
            {
                Platform::Print("Discord RPC: {}\n", payload);
            }
        }

        return true;
    }

    default:
        return true;
    }
}

bool DiscordIpc::WriteFrame(uint32_t opcode, const std::string &payload)
{
    // header is two little endian uint32s: opcode, payload length
    std::string frame;
    frame.resize(8 + payload.size());

    uint32_t length = static_cast<uint32_t>(payload.size());
    for (int i = 0; i < 4; i++)
    {
        frame[i] = static_cast<char>((opcode >> (8 * i)) & 0xFF);
        frame[4 + i] = static_cast<char>((length >> (8 * i)) & 0xFF);
    }

    memcpy(frame.data() + 8, payload.data(), payload.size());
    return RawWrite(frame.data(), frame.size());
}

int DiscordIpc::ReadFrame(uint32_t &opcode, std::string &payload, int timeoutMs)
{
    uint8_t header[8];

    size_t got = 0;
    while (got < sizeof(header))
    {
        // only the first read honors the timeout, once a frame has started it should finish quickly
        int result = RawRead(header + got, sizeof(header) - got, got ? 1000 : timeoutMs);
        if (result <= 0)
        {
            // timeout is only fine if we haven't started a frame
            return (result == 0 && got == 0) ? 0 : -1;
        }

        got += result;
    }

    opcode = 0;
    uint32_t length = 0;
    for (int i = 0; i < 4; i++)
    {
        opcode |= static_cast<uint32_t>(header[i]) << (8 * i);
        length |= static_cast<uint32_t>(header[4 + i]) << (8 * i);
    }

    if (length > MaxPayloadSize)
    {
        return -1;
    }

    payload.resize(length);

    size_t read = 0;
    while (read < length)
    {
        int result = RawRead(payload.data() + read, length - read, 1000);
        if (result <= 0)
        {
            return -1;
        }

        read += result;
    }

    return 1;
}

#if defined(_WIN32)

static HANDLE ToHandle(void *pipe)
{
    return static_cast<HANDLE>(pipe);
}

bool DiscordIpc::OpenTransport()
{
    for (int i = 0; i < 10; i++)
    {
        std::string name = std::format("\\\\?\\pipe\\discord-ipc-{}", i);

        HANDLE pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, 0, nullptr);
        if (pipe != INVALID_HANDLE_VALUE)
        {
            m_pipe = pipe;
            return true;
        }
    }

    return false;
}

void DiscordIpc::CloseTransport()
{
    if (ToHandle(m_pipe) != INVALID_HANDLE_VALUE)
    {
        CloseHandle(ToHandle(m_pipe));
        m_pipe = INVALID_HANDLE_VALUE;
    }
}

bool DiscordIpc::RawWrite(const void *data, size_t size)
{
    if (ToHandle(m_pipe) == INVALID_HANDLE_VALUE)
    {
        return false;
    }

    DWORD written = 0;
    return WriteFile(ToHandle(m_pipe), data, static_cast<DWORD>(size), &written, nullptr) && written == size;
}

int DiscordIpc::RawRead(void *data, size_t size, int timeoutMs)
{
    HANDLE pipe = ToHandle(m_pipe);
    if (pipe == INVALID_HANDLE_VALUE)
    {
        return -1;
    }

    // synchronous pipe handle, so poll for available bytes instead of blocking
    ULONGLONG deadline = GetTickCount64() + timeoutMs;
    for (;;)
    {
        DWORD available = 0;
        if (!PeekNamedPipe(pipe, nullptr, 0, nullptr, &available, nullptr))
        {
            return -1;
        }

        if (available)
        {
            DWORD toRead = static_cast<DWORD>(std::min<size_t>(size, available));
            DWORD bytesRead = 0;
            if (!ReadFile(pipe, data, toRead, &bytesRead, nullptr))
            {
                return -1;
            }

            return static_cast<int>(bytesRead);
        }

        if (GetTickCount64() >= deadline)
        {
            return 0;
        }

        Sleep(5);
    }
}

#else // unix

bool DiscordIpc::OpenTransport()
{
    // same lookup discord-rpc does, plus the sandboxed (snap/flatpak) locations
    std::vector<std::string> directories;

    for (const char *name : { "XDG_RUNTIME_DIR", "TMPDIR", "TMP", "TEMP" })
    {
        const char *value = getenv(name);
        if (value && *value)
        {
            directories.emplace_back(value);
        }
    }

    directories.emplace_back("/tmp");

    std::vector<std::string> candidates;
    for (const std::string &directory : directories)
    {
        std::string base = directory;
        while (base.size() > 1 && base.back() == '/')
        {
            base.pop_back();
        }

        for (const char *suffix : { "", "/snap.discord", "/app/com.discordapp.Discord" })
        {
            for (int i = 0; i < 10; i++)
            {
                candidates.push_back(std::format("{}{}/discord-ipc-{}", base, suffix, i));
            }
        }
    }

    for (const std::string &path : candidates)
    {
        sockaddr_un address{};
        address.sun_family = AF_UNIX;

        if (path.size() >= sizeof(address.sun_path))
        {
            continue;
        }

        memcpy(address.sun_path, path.c_str(), path.size() + 1);

        int sock = socket(AF_UNIX, SOCK_STREAM, 0);
        if (sock < 0)
        {
            continue;
        }

#if defined(SO_NOSIGPIPE)
        int one = 1;
        setsockopt(sock, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

        if (connect(sock, reinterpret_cast<sockaddr *>(&address), sizeof(address)) == 0)
        {
            m_socket = sock;
            return true;
        }

        close(sock);
    }

    return false;
}

void DiscordIpc::CloseTransport()
{
    if (m_socket >= 0)
    {
        close(m_socket);
        m_socket = -1;
    }
}

bool DiscordIpc::RawWrite(const void *data, size_t size)
{
    if (m_socket < 0)
    {
        return false;
    }

    const char *p = static_cast<const char *>(data);
    while (size)
    {
        ssize_t sent = send(m_socket, p, size, SendFlags);
        if (sent < 0)
        {
            if (errno == EINTR)
            {
                continue;
            }

            return false;
        }

        p += sent;
        size -= sent;
    }

    return true;
}

int DiscordIpc::RawRead(void *data, size_t size, int timeoutMs)
{
    if (m_socket < 0)
    {
        return -1;
    }

    pollfd pfd{};
    pfd.fd = m_socket;
    pfd.events = POLLIN;

    int ready = poll(&pfd, 1, timeoutMs);
    if (ready < 0)
    {
        return errno == EINTR ? 0 : -1;
    }

    if (ready == 0)
    {
        return 0;
    }

    ssize_t got = recv(m_socket, data, size, 0);
    if (got <= 0)
    {
        // 0 means discord closed the connection
        return -1;
    }

    return static_cast<int>(got);
}

#endif
