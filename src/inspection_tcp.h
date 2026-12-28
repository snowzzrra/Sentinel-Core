#pragma once
#include <windows.h>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>

namespace sentinel::tcp {
using Id = std::array<uint8_t, 16>;
using Digest = std::array<uint8_t, 32>;
struct Publication {
    uint16_t port = 0;
    int64_t expires = 0;
    std::wstring directory;
    Id run{}, publication{};
    Digest key{}, room{}, control{}, build{};
    ~Publication() { SecureZeroMemory(key.data(), key.size()); }
};
struct Discovery {
    std::wstring base;
    std::string control_hash;
    bool prelaunch = false;
    const char* check = nullptr;
    DWORD error = ERROR_SUCCESS;

    bool fail(const char* reason, DWORD code) {
        check = reason;
        error = code;
        return false;
    }
};
bool unhex(std::string_view, uint8_t*, size_t);
bool discover(Publication&, Discovery&);
bool discover(Publication&);
DWORD WINAPI run(void*);
}
