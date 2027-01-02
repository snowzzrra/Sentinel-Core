// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#include "save_session.h"
#include <windows.h>
#include <algorithm>
#include <charconv>
#include <map>

namespace sentinel::save {
bool RemoteFailure::fail(const char* check, std::string_view key, int64_t wanted, int64_t got) {
    predicate = check;
    file = key.substr(key.find_last_of("/\\") + 1, 259);
    expected = wanted;
    actual = got;
    return false;
}

std::wstring steam_app_directory(uintptr_t remote) {
    const auto account = static_cast<uint32_t>(current_steam_owner(remote));
    if (!account) return {};
    wchar_t path[1024]{};
    const auto n = GetEnvironmentVariableW(L"STEAM_COMPAT_CLIENT_INSTALL_PATH", path, 1024);
    if (n >= 1024) return {};
    DWORD bytes = sizeof(path);
    if (!n && RegGetValueW(HKEY_CURRENT_USER, L"Software\\Valve\\Steam", L"SteamPath",
            RRF_RT_REG_SZ, nullptr, path, &bytes) != ERROR_SUCCESS) return {};
    std::wstring root = path;
    if (root.empty()) return {};
    if (root.front() == L'/') root.insert(0, L"Z:");
    std::replace(root.begin(), root.end(), L'/', L'\\');
    return root + L"\\userdata\\" + std::to_wstring(account) + L"\\782330";
}

namespace {
using Sizes = std::map<std::string, int64_t>;
constexpr auto cache = "remotecache.vdf";

std::string fold(std::string key) {
    for (auto& c : key) if (c >= 'A' && c <= 'Z') c = static_cast<char>(c + ('a' - 'A'));
    return key;
}
bool safe_key(std::string_view key) {
    if (key.empty() || key.size() >= 260 || key.back() == '/') return false;
    while (!key.empty()) {
        const auto slash = key.find('/');
        const auto part = key.substr(0, slash);
        if (part.empty() || part.back() == '.' || part.back() == ' ') return false;
        if (part.find_first_of("\\:<>\"|?*") != part.npos) return false;
        for (unsigned char c : part) if (c < 32) return false;
        if (slash == key.npos) break;
        key.remove_prefix(slash + 1);
    }
    return true;
}
bool valid_prefix(const std::string& prefix) {
    return !prefix.empty() && prefix.back() == '/' && safe_key(prefix.substr(0, prefix.size() - 1));
}
bool scoped(std::string_view key, const std::string& prefix) {
    return steam_name_equal(key.substr(0, prefix.size()), prefix);
}
bool remote_name_at(const char* name, std::string& out) {
    // proton can return unix buffers outside committed windows regions
    std::array<char, 260> text{};
    for (size_t i = 0; name && i < text.size(); ++i) {
        uintptr_t address = 0; SIZE_T copied = 0;
        if (!engine::add(reinterpret_cast<uintptr_t>(name), i, 1, address) ||
            !ReadProcessMemory(GetCurrentProcess(), reinterpret_cast<const void*>(address), &text[i], 1, &copied) || copied != 1)
            return false;
        if (!text[i]) { out.assign(text.data(), i); return i != 0; }
    }
    return false;
}
bool enumerate(const RecoveryTransport& t, const std::string& prefix, uint64_t deadline,
               std::vector<RemoteEntry>& files, RemoteFailure& failure) {
    files.clear();
    const auto count = t.count(t.remote);
    failure.count = count;
    if (count < 0 || count > 100000) return failure.fail("remote_file_count_invalid", "remote");
    for (int32_t i = 0; i < count; ++i) {
        failure.index = i;
        if (GetTickCount64() > deadline) return failure.fail("remote_scan_deadline", "remote");
        RemoteEntry entry{{}, 0, i};
        if (!remote_name_at(t.name(t.remote, i, &entry.size), entry.name))
            return failure.fail("remote_filename_unreadable", "remote");
        if (!scoped(entry.name, prefix)) continue;
        if (!safe_key(entry.name)) return failure.fail("remote_unsafe_path", entry.name);
        files.push_back(std::move(entry));
    }
    failure.index = -1;
    if (GetTickCount64() > deadline) return failure.fail("remote_scan_deadline", "remote");
    return true;
}

struct Vdf {
    std::string_view text;
    const std::string& prefix;
    RemoteFailure& failure;
    Sizes sizes;

    bool take(char token) {
        const auto pos = text.find_first_not_of(" \r\n\t");
        if (pos == text.npos || text[pos] != token) return false;
        text.remove_prefix(pos + 1);
        return true;
    }
    bool quoted(std::string_view& out) {
        if (!take('"')) return false;
        const auto end = text.find('"');
        if (end == text.npos) return false;
        out = text.substr(0, end);
        text.remove_prefix(end + 1);
        return out.find_first_of("\r\n") == out.npos;
    }
    bool record(std::string_view key) {
        std::string_view field, value;
        int64_t size = -1;
        while (!take('}')) {
            if (!quoted(field) || !quoted(value)) return failure.fail("remote_cache_parse_error", key);
            if (field != "size") continue;
            if (size >= 0) return failure.fail("remote_cache_parse_error", key);
            const auto end = value.data() + value.size();
            const auto number = std::from_chars(value.data(), end, size);
            if (number.ec != std::errc{} || number.ptr != end || size < 0)
                return failure.fail("remote_cache_parse_error", key);
        }
        if (!scoped(key, prefix)) return true;
        if (size < 0) return failure.fail("remote_cache_parse_error", key);
        if (!sizes.emplace(fold(std::string(key)), size).second) return failure.fail("remote_cache_duplicate", key);
        return true;
    }
    bool parse() {
        std::string_view key, value;
        if (text.find('\0') != text.npos || !quoted(key) || key != "782330" || !take('{'))
            return failure.fail("remote_cache_parse_error", cache);
        while (!take('}')) {
            if (!quoted(key)) return failure.fail("remote_cache_parse_error", cache);
            if (take('{')) {
                if (!safe_key(key)) return failure.fail("remote_cache_unsafe_path", key);
                if (!record(key)) return false;
            } else if (!quoted(value) || scoped(key, prefix)) return failure.fail("remote_cache_parse_error", cache);
        }
        if (text.find_first_not_of(" \t\r\n") != text.npos) return failure.fail("remote_cache_parse_error", cache);
        return true;
    }
};

bool missing(const storage::Result& r) {
    return r.win32_error == ERROR_FILE_NOT_FOUND || r.win32_error == ERROR_PATH_NOT_FOUND;
}
bool directory_sizes(const std::wstring& app, const std::string& prefix, uint64_t deadline,
                     Sizes& sizes, RemoteFailure& failure) {
    std::wstring folder(prefix.begin(), prefix.end() - 1);
    std::replace(folder.begin(), folder.end(), L'/', L'\\');
    std::vector<storage::SteamFile> entries;
    std::string failed;
    const auto r = storage::list_steam_files(app + L"\\remote\\" + folder, deadline, entries, failed);
    if (!r.ok() && !(missing(r) && failed.empty()))
        return failure.io(r, failed.empty() ? "remote" : failed);
    for (const auto& entry : entries) {
        const auto key = prefix + entry.name;
        if (!sizes.emplace(fold(key), entry.size).second) return failure.fail("remote_directory_duplicate", key);
    }
    return true;
}
bool compare_sizes(const Sizes& expected, const Sizes& actual, RemoteFailure& failure, bool cached = false) {
    for (const auto& [key, size] : expected) {
        const auto it = actual.find(key);
        if (it == actual.end()) return failure.fail("remote_missing", key, size);
        if (it->second != size) return failure.fail(cached ? "remote_cache_size_mismatch" : "remote_size_mismatch", key, size, it->second);
    }
    for (const auto& [key, size] : actual)
        if (!expected.count(key)) return failure.fail(cached ? "remote_cache_entry_missing" : "remote_sdk_entry_missing", key, -1, size);
    return true;
}
struct Sample {
    std::string bytes;
    Sizes disk;

    bool matches(const Sample& other, RemoteFailure& failure) const {
        if (bytes != other.bytes)
            return failure.fail("remote_changed_during_read", cache);
        if (compare_sizes(disk, other.disk, failure)) return true;
        failure.predicate = "remote_changed_during_read";
        return false;
    }
};
bool sample(const RecoveryTransport& t, const std::string& prefix, uint64_t deadline, bool live,
            Sample& out, std::vector<RemoteEntry>& files, RemoteFailure& failure) {
    // steam's cache can be locked right after the game saves
    if (!live) {
        const auto r = storage::read_steam_cache(t.app_directory, out.bytes);
        if (!r.ok()) return failure.io(r, cache);
    }
    if (!enumerate(t, prefix, deadline, files, failure)) return false;
    if (!directory_sizes(t.app_directory, prefix, deadline, out.disk, failure)) return false;
    Sizes sdk;
    for (const auto& file : files) {
        if (!sdk.emplace(fold(file.name), file.size).second) return failure.fail("remote_duplicate", file.name);
    }
    return compare_sizes(sdk, out.disk, failure);
}
bool validate_cache(const Sample& current, const std::string& prefix, RemoteFailure& failure) {
    Vdf parsed{current.bytes, prefix, failure, {}};
    return parsed.parse() && compare_sizes(parsed.sizes, current.disk, failure, true);
}
bool busy(const RemoteFailure& failure) {
    return failure.win32_error == ERROR_SHARING_VIOLATION || failure.win32_error == ERROR_LOCK_VIOLATION;
}
}

bool RemoteFailure::io(const storage::Result& r, const std::string& key) {
    const char* reason = "remote_read_failed";
    if (missing(r)) reason = "remote_missing";
    else if (r.outcome == storage::Outcome::unsafe_path || r.outcome == storage::Outcome::invalid_descriptor)
        reason = "remote_unsafe_path";
    else if (r.outcome == storage::Outcome::limit_exceeded) reason = "remote_limit_exceeded";
    else if (r.win32_error == ERROR_TIMEOUT) reason = "remote_scan_deadline";
    else if (r.win32_error == ERROR_RETRY || r.win32_error == ERROR_SHARING_VIOLATION)
        reason = "remote_changed_during_read";
    else if (r.outcome == storage::Outcome::corrupt_manifest) reason = "remote_parse_error";
    win32_error = r.win32_error;
    return fail(reason, key);
}

bool read_remote_inventory(const RecoveryTransport& t, const std::string& prefix, uint64_t deadline,
                           bool live, std::vector<RemoteEntry>& files, RemoteFailure& failure) {
    if (!valid_prefix(prefix)) return failure.fail("remote_unsafe_path", prefix);
    if (t.app_directory.empty()) {
        if (GetModuleHandleW(L"steam_api64.dll")) return failure.fail("remote_directory_unavailable", "remote");
        return enumerate(t, prefix, deadline, files, failure);
    }
    Sample previous;
    bool ready = false;
    const auto busy_until = std::min(deadline, GetTickCount64() + 5000);
    for (unsigned attempt = 0; attempt < 5; ++attempt) {
        if (attempt > 1) Sleep(10);
        if (GetTickCount64() > deadline) return failure.fail("remote_scan_deadline", cache);
        failure = {};
        Sample current;
        if (!sample(t, prefix, deadline, live, current, files, failure)) {
            ready = false;
            if (busy(failure) && GetTickCount64() < busy_until) {
                Sleep(25);
                attempt = 0;
            }
            continue;
        }
        if (!ready) failure.fail("remote_changed_during_read", cache);
        else if (previous.matches(current, failure) && (live || validate_cache(current, prefix, failure)))
            return true;
        previous = std::move(current);
        ready = true;
    }
    return false;
}
}
