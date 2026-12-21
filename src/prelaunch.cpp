#include "prelaunch.h"
#include <windows.h>
#include <charconv>
#include <sstream>
namespace sentinel::prelaunch {
namespace {
storage::Result refused(DWORD error) { return {storage::Outcome::invalid_descriptor, error}; }
bool hex(const std::string& text, size_t length) {
    return text.size() == length && text.find_first_not_of("0123456789abcdef") == std::string::npos;
}
bool number(const std::string& text, uint64_t& value) {
    const auto result = std::from_chars(text.data(), text.data()+text.size(), value);
    return result.ec == std::errc{} && result.ptr == text.data()+text.size() && std::to_string(value) == text;
}
}
static bool read_control_field(std::istream& input, std::string& value, const char* prefix) {
    const std::string_view expected(prefix);
    return static_cast<bool>(std::getline(input, value)) && value.substr(0, expected.size()) == expected;
}

static bool valid_run_identity(const std::string& run, const std::string& reference, const std::string& owner,
                               const std::string& created) {
    uint64_t pid = 0, creation = 0;
    return hex(run, 32) && hex(reference, 64) && number(owner, pid) && pid && pid <= MAXDWORD &&
           number(created, creation);
}

static storage::Result parse_run_control(const std::string& text, storage::Descriptor& descriptor,
                                         std::string& run) {
    std::istringstream input(text);
    std::string version, reference, owner, created;
    if (!std::getline(input, version) || version != "sentinel-run-v1" ||
        !read_control_field(input, run, "run=") || !read_control_field(input, reference, "protection=") ||
        !read_control_field(input, owner, "owner=") || !read_control_field(input, created, "created="))
        return refused(ERROR_INVALID_DATA);
    run.erase(0, 4);
    reference.erase(0, 11);
    owner.erase(0, 6);
    created.erase(0, 8);
    if (!valid_run_identity(run, reference, owner, created))
        return refused(ERROR_INVALID_DATA);
    const auto position = input.tellg();
    if (position < 0) return refused(ERROR_INVALID_DATA);
    const auto result =
        storage::parse_descriptor(std::string_view(text).substr(static_cast<size_t>(position)), descriptor);
    if (!result.ok()) return result;
    return {};
}

static std::wstring local_path() {
    std::wstring path(32761,L'\0');
    const DWORD size = GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
    if (!size || size >= path.size()) return {};
    path.resize(size);
    path.resize(path.find_last_of(L"\\/")+1);
    return path + L"sentinel-prelaunch.txt";
}
static TcpControl prepared;
const TcpControl& tcp_control() { return prepared; }

storage::Result prepare_tcp() {
    const auto path = local_path();
    if (path.empty()) return refused(ERROR_BAD_PATHNAME);
    std::string text;
    auto result = storage::read_control_text(path.c_str(), text);
    if (!result.ok()) return result;
    result = storage::digest(text, prepared.hash);
    if (!result.ok()) return result;
    result = parse_run_control(text, prepared.descriptor, prepared.run);
    if (!result.ok()) return result;
    return storage::namespace_id(prepared.descriptor.identity, prepared.room);
}
bool control_matches() {
    std::string text, hash;
    return storage::read_control_text(local_path().c_str(), text).ok() &&
        storage::digest(text, hash).ok() && hash == prepared.hash;
}
}
