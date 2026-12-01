#pragma once

// minimal discord rich presence client. talks to the local discord client
// over its ipc pipe (windows) or unix socket (linux/macos), no sdk needed.
//
// not thread safe, use from a single thread

class DiscordIpc final : public NonCopyable
{
public:
    DiscordIpc() = default;
    ~DiscordIpc();

    // connect and handshake with the discord client. fails if discord isn't running
    bool Connect(const std::string &appId);
    void Close();

    bool IsConnected() const { return m_connected; }

    // activityJson is the json object for the "activity" field,
    // pass an empty string to clear the presence
    bool SetActivity(const std::string &activityJson);

    // process anything discord sent us (pings, errors, close) and notice disconnects
    void Poll();

private:
    bool OpenTransport();
    void CloseTransport();

    bool WriteFrame(uint32_t opcode, const std::string &payload);
    // returns 1 if a frame was read, 0 on timeout, -1 on error/disconnect
    int ReadFrame(uint32_t &opcode, std::string &payload, int timeoutMs);

    bool HandleFrame(uint32_t opcode, const std::string &payload);

    bool RawWrite(const void *data, size_t size);
    // returns the number of bytes read, 0 on timeout, -1 on error/disconnect
    int RawRead(void *data, size_t size, int timeoutMs);

#if defined(_WIN32)
    void *m_pipe{ reinterpret_cast<void *>(static_cast<intptr_t>(-1)) };
#else
    int m_socket{ -1 };
#endif

    bool m_connected{};
    uint32_t m_nonce{};
};
