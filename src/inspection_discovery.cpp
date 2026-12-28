#include "inspection_tcp.h"
#include "prelaunch.h"
#include "save_storage.h"
#include "win_io.h"
#include <aclapi.h>
#include <algorithm>
#include <charconv>
#include <ctime>
#include <string>

namespace sentinel::tcp {
bool unhex(std::string_view text, uint8_t* out, size_t size) {
    if (text.size() != size * 2) return false;
    for (size_t i = 0; i < size; ++i) {
        const auto first = text.data() + 2 * i;
        const auto result = std::from_chars(first, first + 2, out[i], 16);
        if (result.ec != std::errc{} || result.ptr != first + 2) return false;
    }
    return true;
}
namespace {
std::wstring environment_base(DWORD& error) {
    std::wstring root(32768, L'\0');
    const auto n = GetEnvironmentVariableW(L"LOCALAPPDATA", root.data(), static_cast<DWORD>(root.size()));
    if (!n) { error = GetLastError(); return {}; }
    if (n < 3 || n >= root.size() || root[1] != L':' || root[2] != L'\\') {
        error = ERROR_BAD_PATHNAME;
        return {};
    }
    root.resize(n);
    return root;
}
bool restricted(PACL acl, PSID user) {
    if (!acl || !IsValidAcl(acl)) return false;
    for (DWORD i = 0; i < acl->AceCount; ++i) {
        void* raw = nullptr;
        if (!GetAce(acl, i, &raw)) return false;
        auto* ace = static_cast<ACCESS_ALLOWED_ACE*>(raw);
        if (ace->Header.AceType == ACCESS_DENIED_ACE_TYPE) continue;
        if (ace->Header.AceType != ACCESS_ALLOWED_ACE_TYPE) return false;
        auto* sid = &ace->SidStart;
        if (!EqualSid(user, sid) && !IsWellKnownSid(sid, WinLocalSystemSid) &&
            !IsWellKnownSid(sid, WinBuiltinAdministratorsSid)) return false;
    }
    return true;
}
bool private_file(void* file, Discovery& status) {
    Handle token;
    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value))
        return status.fail("process_token", GetLastError());
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD size = 0;
    if (!GetTokenInformation(token.value, TokenUser, buffer, sizeof(buffer), &size))
        return status.fail("token_user", GetLastError());
    const auto user = reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid;
    PSID owner = nullptr;
    PACL acl = nullptr; PSECURITY_DESCRIPTOR sd = nullptr;
    const auto error = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                       &owner, nullptr, &acl, nullptr, &sd);
    if (error != ERROR_SUCCESS) return status.fail("security_info", error);
    bool ok = true;
    if (!owner || !EqualSid(owner, user)) ok = status.fail("owner", ERROR_ACCESS_DENIED);
    else if (!restricted(acl, user)) ok = status.fail("acl", ERROR_ACCESS_DENIED);
    LocalFree(sd);
    return ok;
}
struct Reader {
    std::string_view s;
    void spaces() { s.remove_prefix(std::min(s.size(), s.find_first_not_of(" \t\r\n"))); }
    bool take(char c) {
        spaces();
        if (s.empty() || s.front() != c) return false;
        s.remove_prefix(1);
        return true;
    }
    bool quoted(std::string_view& value) {
        if (!take('"')) return false;
        const auto n = s.find_first_of("\"\\");
        if (n == s.npos || s[n] != '"') return false;
        value = s.substr(0, n);
        s.remove_prefix(n + 1);
        return true;
    }
    template<size_t N> bool hex(std::array<uint8_t, N>& dst) {
        std::string_view value;
        return quoted(value) && unhex(value, dst.data(), N);
    }
    bool number(int64_t& out) {
        spaces();
        if (s.empty() || s.front() < '1' || s.front() > '9') return false;
        const auto result = std::from_chars(s.data(), s.data() + s.size(), out);
        if (result.ec != std::errc{}) return false;
        s.remove_prefix(static_cast<size_t>(result.ptr - s.data()));
        return true;
    }
    bool numeric(std::string_view name, Publication& p) {
        int64_t n = 0;
        if (!number(n)) return false;
        if (name == "wire") return n == 2;
        if (name == "schema" || name == "transport") return n == 1;
        if (name == "expires_at") { p.expires = n; return true; }
        if (name != "port" || n > 65535) return false;
        p.port = static_cast<uint16_t>(n);
        return true;
    }
    bool field(std::string_view name, Publication& p) {
        if (name == "key") return hex(p.key);
        if (name == "run_id") return hex(p.run);
        if (name == "publication_id") return hex(p.publication);
        if (name == "namespace") return hex(p.room);
        if (name == "control_sha256") return hex(p.control);
        if (name == "core_build_id") return hex(p.build);
        return numeric(name, p);
    }
    bool parse(Publication& p) {
        std::array<std::string_view, 11> seen{};
        if (!take('{')) return false;
        for (size_t i = 0; i < seen.size(); ++i) {
            if (i && !take(',')) return false;
            if (!quoted(seen[i]) || !take(':')) return false;
            if (std::count(seen.begin(), seen.end(), seen[i]) != 1) return false;
            if (!field(seen[i], p)) return false;
        }
        if (!take('}')) return false;
        spaces();
        return s.empty();
    }
};
struct Text {
    std::string bytes;
    ~Text() { SecureZeroMemory(bytes.data(), bytes.size()); }
};
bool read_publication(Publication& p, Discovery& status) {
    Text text;
    const auto file = status.base + L"\\SentinelCore\\DoomEternalAP\\client.json";
    bool opened = false;
    const auto result = storage::read_checked_text(file.c_str(), text.bytes, 4096, [&](void* handle) {
        opened = true;
        return private_file(handle, status);
    });
    if (status.check) return false;
    if (!result.ok()) {
        if (result.outcome == storage::Outcome::unsafe_path)
            return status.fail("unsafe_path", result.win32_error);
        return status.fail(opened ? "read" : "open", result.win32_error);
    }
    p.directory = file.substr(0, file.find_last_of(L'\\'));
    const auto now = std::time(nullptr);
    if (!Reader{text.bytes}.parse(p)) return status.fail("format", ERROR_INVALID_DATA);
    if (now < 0) return status.fail("clock", ERROR_GEN_FAILURE);
    if (p.expires <= now) return status.fail("expired", ERROR_TIMEOUT);
    return true;
}
bool missing(const Discovery& status) {
    return status.check && std::string_view(status.check) == "open" &&
        (status.error == ERROR_FILE_NOT_FOUND || status.error == ERROR_PATH_NOT_FOUND);
}
}
bool discover(Publication& p, Discovery& status) {
    status = {};
    status.base = prelaunch::launcher_base(status.prelaunch, status.control_hash);
    if (!status.base.empty()) {
        if (read_publication(p, status)) return true;
        if (!missing(status)) return false;
    }
    DWORD error = ERROR_SUCCESS;
    auto fallback = environment_base(error);
    if (fallback.empty()) {
        if (status.base.empty()) status.fail("local_app_data", error);
        return false;
    }
    if (fallback == status.base) return false;
    status.base.swap(fallback);
    status.check = nullptr;
    status.error = ERROR_SUCCESS;
    if (read_publication(p, status)) return true;
    if (missing(status) && !fallback.empty()) status.base.swap(fallback);
    return false;
}
bool discover(Publication& p) {
    Discovery status;
    return discover(p, status);
}
}
