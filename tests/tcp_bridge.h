#pragma once
#include <winsock2.h>
#include "protocol_v2.h"
#include <filesystem>
#include <memory>

namespace test_tcp {
struct Program {
    std::filesystem::path root, exe;
    Program(const std::filesystem::path& source, unsigned sequence);
    ~Program();
    Program(const Program&) = delete;
    Program& operator=(const Program&) = delete;
};

class Session {
    struct State;
    std::unique_ptr<State> state;
public:
    explicit Session(const std::filesystem::path& root);
    ~Session();
    SOCKET attach(HANDLE process);
    void inherit_for_probe() const;
    void reconnect_after_probe();
    void detach();
    SOCKET socket() const;
};
Session& local();
void fake_pair(SOCKET& client, SOCKET& server);
void unshare(DWORD pid);
void send_bytes(SOCKET fd, const sentinel::generated::Bytes& bytes, bool fragment = false);
sentinel::generated::wire_header_2 read_frame(SOCKET fd, sentinel::generated::Bytes& body, bool response);
// windows reports either error when a byte is sent as the peer closes
inline bool closed_by_peer(int error) { return error == WSAECONNRESET || error == WSAECONNABORTED; }
void expect_closed(SOCKET fd);
}
