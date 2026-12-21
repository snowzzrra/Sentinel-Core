#include <winsock2.h>
#include <bcrypt.h>
#include "tcp_bridge.h"
#include "sentinel_version.h"
#include "inspection_tcp.h"
#include "save_startup_gate.h"
#include "save_storage.h"
#include "sentinel_save.h"
#include "protocol_v2.h"
#include "win_io.h"
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <future>
#include <stdexcept>
#include <string>

namespace {
using namespace sentinel;
using std::string;
namespace fs = std::filesystem;
#ifdef SC_TEST_BRIDGE
#define CHECK(x) do { if (!(x)) { \
    std::fprintf(stderr, "FAIL tcp bridge line %d: %s (win32=%lu)\n", __LINE__, #x, GetLastError()); \
    std::exit(1); \
} } while (false)
#else
#define CHECK(x) do { if (!(x)) throw std::runtime_error(#x); } while (false)
#endif

struct Socket {
    SOCKET fd;
    ~Socket() { if (fd != INVALID_SOCKET) closesocket(fd); }
};
struct Child {
    Handle stop, process;
    ~Child() {
        if (stop) SetEvent(stop.value);
        if (process) WaitForSingleObject(process.value, 6000);
    }
    void start(const fs::path& exe, const wchar_t* expected = L"prepared") {
        const auto event = L"Local\\SentinelTcpTest-" + std::to_wstring(GetCurrentProcessId());
        stop.value = CreateEventW(nullptr, TRUE, FALSE, event.c_str());
        CHECK(stop && GetLastError() != ERROR_ALREADY_EXISTS);
        auto command = L"\"" + exe.wstring() + L"\" --child " + event + L" " + expected;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        CHECK(CreateProcessW(exe.c_str(), command.data(), nullptr, nullptr, FALSE, 0, nullptr, exe.parent_path().c_str(), &startup, &info));
        CloseHandle(info.hThread);
        process.value = info.hProcess;
    }
    void shutdown() {
        CHECK(SetEvent(stop.value));
        CHECK(WaitForSingleObject(process.value, 16000) == WAIT_OBJECT_0);
        DWORD code = 1;
        CHECK(GetExitCodeProcess(process.value, &code) && code == 0);
    }
};

void publish(const fs::path& path, const string& contents, bool public_read = false) {
    Handle token;
    CHECK(OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token.value));
    alignas(TOKEN_USER) BYTE buffer[sizeof(TOKEN_USER) + SECURITY_MAX_SID_SIZE]{};
    DWORD count = 0;
    CHECK(GetTokenInformation(token.value, TokenUser, buffer, sizeof(buffer), &count));
    PSID sid = reinterpret_cast<TOKEN_USER*>(buffer)->User.Sid;
    alignas(ACL) BYTE data[256]{};
    auto* acl = reinterpret_cast<PACL>(data);
    CHECK(InitializeAcl(acl, sizeof(data), ACL_REVISION));
    CHECK(AddAccessAllowedAce(acl, ACL_REVISION, FILE_ALL_ACCESS, sid));
    if (public_read) {
        BYTE world[SECURITY_MAX_SID_SIZE]{};
        DWORD size = sizeof(world);
        CHECK(CreateWellKnownSid(WinWorldSid, nullptr, world, &size));
        CHECK(AddAccessAllowedAce(acl, ACL_REVISION, FILE_GENERIC_READ, world));
    }
    SECURITY_DESCRIPTOR sd{};
    CHECK(InitializeSecurityDescriptor(&sd, SECURITY_DESCRIPTOR_REVISION));
    CHECK(SetSecurityDescriptorOwner(&sd, sid, FALSE));
    CHECK(SetSecurityDescriptorDacl(&sd, TRUE, acl, FALSE));
    CHECK(SetSecurityDescriptorControl(&sd, SE_DACL_PROTECTED, SE_DACL_PROTECTED));
    SECURITY_ATTRIBUTES sa{sizeof(sa), &sd, FALSE};
    const auto temp = path.wstring() + L".tmp";
    {
        Handle file(CreateFileW(temp.c_str(), GENERIC_WRITE, 0, &sa, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr));
        CHECK(file);
        CHECK(WriteFile(file.value, contents.data(), static_cast<DWORD>(contents.size()), &count, nullptr));
        CHECK(count == contents.size());
    }
    CHECK(MoveFileExW(temp.c_str(), path.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH));
}
struct Fixture {
    string room, control;
    sc_status core{};
    uint16_t port = 0;
    fs::path file;
    void prepare(const fs::path& root) {
        CHECK(SetEnvironmentVariableW(L"LOCALAPPDATA", root.c_str()));
        file = root / L"SentinelCore" / L"DoomEternalAP" / L"client.json";
        CHECK(fs::create_directories(file.parent_path()));
#ifdef SC_TEST_BRIDGE
        strcpy_s(core.version, SC_PRODUCT_VERSION);
        strcpy_s(core.build_id, SC_BUILD_ID);
#else
        CHECK(sc_inspect(SC_ABI_VERSION, sizeof(core), &core) == SC_OK);
#endif
        storage::Descriptor descriptor;
        descriptor.identity = {"tcp", 0u, 1u, string(64, 'a')};
        descriptor.root = root.wstring();
        std::unique_ptr<storage::Namespace> session;
        CHECK(storage::prepare(descriptor, session).ok());
        room = session->metadata().namespace_id;
        session.reset();
        const auto text = "sentinel-run-v1\nrun=" + string(32, '1') + "\nprotection=" + string(64, 'a') +
            "\nowner=4294967295\ncreated=1"
            "\nsentinel-test-session-v3\nseed_hex=746370\nteam=0\nslot=1\ngeneration_fingerprint=" +
            string(64, 'a') + "\nslot_data_revision=0.7.0\nsession_mod_contract_revision=2\n"
            "provenance=synthetic-fixture\nroot=" + root.u8string() + "\n";
        CHECK(storage::digest(text, control).ok());
        publish(root / L"sentinel-prelaunch.txt", text);
    }
    string json(char key = 'a', char publication = '2') const {
        return "{\"schema\":1,\"transport\":1,\"wire\":2,\"port\":" + std::to_string(port) +
            ",\"key\":\"" + string(64, key) + "\",\"run_id\":\"" + string(32, '1') +
            "\",\"publication_id\":\"" + string(32, publication) + "\",\"namespace\":\"" + room +
            "\",\"control_sha256\":\"" + control + "\",\"core_build_id\":\"" + core.build_id +
            "\",\"expires_at\":" + std::to_string(std::time(nullptr) + 120) + "}";
    }
};

#ifndef SC_TEST_BRIDGE
void discovery(const Fixture& f) {
    const string valid = f.json();
    auto accepts = [&](const string& text) {
        publish(f.file, text);
        tcp::Publication p;
        return tcp::discover(p);
    };
    CHECK(accepts(valid + string(4096 - valid.size(), ' ')));
    CHECK(!accepts(valid + string(4097 - valid.size(), ' ')));
    CHECK(!accepts(valid.substr(0, valid.size() - 1)));
    CHECK(!accepts(valid + "x"));
    CHECK(!accepts("{\"port\":1," + valid.substr(1)));
    CHECK(!accepts(valid.substr(0, valid.rfind(':') + 1) + "1}"));
    CHECK(!accepts(f.json('x')));
    CHECK(accepts(valid));
    publish(f.file, valid, true);
    tcp::Publication insecure;
    CHECK(!tcp::discover(insecure));
    CHECK(accepts(valid));
}
#endif

uint16_t listen_local(SOCKET fd) {
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    CHECK(bind(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) == 0);
    CHECK(listen(fd, 4) == 0);
    int size = sizeof(addr);
    CHECK(getsockname(fd, reinterpret_cast<sockaddr*>(&addr), &size) == 0);
    return ntohs(addr.sin_port);
}
SOCKET next(SOCKET listener) {
    fd_set read{};
    FD_ZERO(&read);
    FD_SET(listener, &read);
    timeval delay{6, 0};
    CHECK(select(0, &read, nullptr, nullptr, &delay) == 1);
    const auto fd = accept(listener, nullptr, nullptr);
    CHECK(fd != INVALID_SOCKET);
    const int timeout = 4000, one = 1;
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)));
    CHECK(!setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout), sizeof(timeout)));
    CHECK(!setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one)));
    return fd;
}
void send_all(SOCKET fd, const string& data) {
    size_t offset = 0;
    while (offset < data.size()) {
        const int n = send(fd, data.data() + offset, static_cast<int>(data.size() - offset), 0);
        CHECK(n > 0);
        offset += static_cast<size_t>(n);
    }
}
string receive(SOCKET fd, size_t size) {
    string out(size, '\0');
    size_t offset = 0;
    while (offset < size) {
        const int n = recv(fd, out.data() + offset, static_cast<int>(size - offset), 0);
        CHECK(n > 0);
        offset += static_cast<size_t>(n);
    }
    return out;
}
string be(uint64_t value, unsigned width) {
    string bytes(width, '\0');
    for (auto& c : bytes) c = static_cast<char>(value >> (8 * --width));
    return bytes;
}
string raw(const string& hex) {
    string out;
    for (size_t i = 0; i < hex.size(); i += 2) out.push_back(static_cast<char>(std::stoul(hex.substr(i, 2), nullptr, 16)));
    return out;
}
string header(unsigned type, unsigned size) {
    return "DEAP" + be(1, 2) + be(type, 2) + be(size, 4);
}
string mac(int byte, string input) {
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    uint8_t key[32];
    std::memset(key, byte, sizeof(key));
    string result(32, '\0');
    CHECK(BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) >= 0);
    CHECK(BCryptCreateHash(alg, &hash, nullptr, 0, key, sizeof(key), 0) >= 0);
    CHECK(BCryptHashData(hash, reinterpret_cast<PUCHAR>(input.data()), static_cast<ULONG>(input.size()), 0) >= 0);
    CHECK(BCryptFinishHash(hash, reinterpret_cast<PUCHAR>(result.data()), 32, 0) >= 0);
    CHECK(BCryptDestroyHash(hash) >= 0);
    CHECK(BCryptCloseAlgorithmProvider(alg, 0) >= 0);
    return result;
}
void hello(SOCKET fd, const string& fields) {
    generated::Bytes request;
    generated::wire_header_2 h{generated::wire_magic, 2, 6, 0, 0, 7, 0, 0};
    CHECK(v2::frame(h, {}, request));
    send_all(fd, string(request.begin(), request.end()));
    const auto head = receive(fd, 32);
    CHECK(v2::header({head.begin(), head.end()}, h, true));
    CHECK(h.operation == 6 && h.correlation_id == 7 && !h.result);
    const auto body = receive(fd, h.payload_length);
    generated::hello_result reply;
    CHECK(generated::decode({body.begin(), body.end()}, reply));
    CHECK(reply.max_frame == 16384 && !reply.supported.empty());
    const auto& s = reply.scope;
    CHECK(fields.substr(160, 12) == be(s.pid, 4) + be(s.process_created, 8));
    CHECK(fields.substr(172, 16) == string(s.instance_id.begin(), s.instance_id.end()));
    CHECK(fields.substr(188, 8) == be(s.generation, 8));
}
enum class Case { bad_key, wrong_port, good, rotated, replay };
struct Bridge {
    const Fixture& f;
    HANDLE process;
    string instance, nonce;
    uint64_t sequence = 0;
    void verify(const string& fields) {
        uint64_t created = 0;
        CHECK(process_time(process, created));
        CHECK(fields.substr(32, 64) == raw(f.room) + raw(f.control));
        CHECK(fields.substr(96, 32) == string(f.core.version, 32));
        CHECK(fields.substr(128, 32) == raw(f.core.build_id));
        CHECK(fields.substr(160, 12) == be(GetProcessId(process), 4) + be(created, 8));
        if (instance.empty()) instance = fields.substr(172, 16);
        CHECK(instance == fields.substr(172, 16));
        CHECK(nonce != fields.substr(0, 32));
        nonce = fields.substr(0, 32);
    }
    void exchange(SOCKET fd, Case which) {
        const bool rotated = which == Case::rotated;
        const int key = rotated ? 0xbb : 0xaa;
        const string run(16, '\x11'), id = string(8, 'C') + be(++sequence, 8);
        const auto challenge = be(2, 2) + be(f.port, 2) + run + string(16, rotated ? '\x55' : '\x22') +
            string(24, 'N') + be(sequence, 8);
        send_all(fd, header(1, 68) + challenge);
        CHECK(receive(fd, 12) == header(2, 228));
        const auto fields = receive(fd, 196);
        verify(fields);
        auto t = "DEAP" + be(1, 2) + challenge + fields;
        const auto core = receive(fd, 32);
        CHECK(core == mac(key, "doom-eap/core/v1" + t));
        if (which == Case::wrong_port) t[9] ^= 1;
        const auto bridge = mac(which == Case::bad_key ? 0xcc : key, "doom-eap/bridge/v1" + t + core + id);
        send_all(fd, header(3, 64) + run + id + bridge);
        if (which == Case::bad_key || which == Case::wrong_port) {
            char byte = 0;
            const auto n = recv(fd, &byte, 1, 0);
            CHECK(n == 0 || (n == SOCKET_ERROR && WSAGetLastError() == WSAECONNRESET));
            return;
        }
        CHECK(receive(fd, 12) == header(4, 32));
        CHECK(receive(fd, 32) == mac(key, "doom-eap/finish/v1" + t + core + bridge + id));
        if (which == Case::replay) {
            char byte = 0;
            const auto n = recv(fd, &byte, 1, 0);
            CHECK(n == 0 || (n == SOCKET_ERROR && WSAGetLastError() == WSAECONNRESET));
        } else hello(fd, fields);
    }
};
}
#ifdef SC_TEST_BRIDGE
namespace test_tcp {
using namespace sentinel;
using std::string;
namespace fs = std::filesystem;
Program::Program(const fs::path& source, unsigned sequence) {
    root = fs::canonical(fs::temp_directory_path()) /
        ("sc-tcp-" + std::to_string(GetCurrentProcessId()) + "-" + std::to_string(sequence));
    CHECK(fs::create_directory(root));
    exe = root / L"host.exe";
    CHECK(fs::copy_file(source, exe));
}
Program::~Program() {
    std::error_code error;
    fs::remove_all(root, error);
    if (error) std::fprintf(stderr, "tcp fixture cleanup: %s\n", error.message().c_str());
}

struct Network {
    Network() {
        WSADATA data{};
        CHECK(!WSAStartup(MAKEWORD(2, 2), &data));
    }
    ~Network() { WSACleanup(); }
};
struct Session::State {
    Network network;
    Fixture fixture;
    Socket listener{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)}, link{INVALID_SOCKET};
    Bridge proof{fixture, nullptr, {}, {}};
    DWORD pid = 0;
};
Session::Session(const fs::path& root) : state(std::make_unique<State>()) {
    auto& f = state->fixture;
    f.prepare(root);
    CHECK(SetHandleInformation(reinterpret_cast<HANDLE>(state->listener.fd), HANDLE_FLAG_INHERIT, 0));
    f.port = listen_local(state->listener.fd);
    publish(f.file, f.json());
}
Session::~Session() { detach(); }
Session& local() {
    static Session session(fs::current_path());
    return session;
}
static string name(DWORD pid) {
    return "SENTINEL_TEST_SOCKET_" + std::to_string(pid);
}
static void share(DWORD pid, SOCKET fd) {
    CHECK(SetHandleInformation(reinterpret_cast<HANDLE>(fd), HANDLE_FLAG_INHERIT, 0));
    CHECK(SetEnvironmentVariableA(name(pid).c_str(), std::to_string(fd).c_str()));
}
void unshare(DWORD pid) {
    SetEnvironmentVariableA(name(pid).c_str(), nullptr);
}
void Session::detach() {
    if (state->pid) unshare(state->pid);
    state->pid = 0;
    if (socket() != INVALID_SOCKET) closesocket(socket());
    state->link.fd = INVALID_SOCKET;
}
SOCKET Session::socket() const { return state->link.fd; }
SOCKET Session::attach(HANDLE process) {
    detach();
    state->proof.process = process;
    state->link.fd = next(state->listener.fd);
    state->proof.exchange(socket(), Case::good);
    state->pid = GetProcessId(process);
    share(state->pid, socket());
    return socket();
}
void Session::inherit_for_probe() const {
    CHECK(SetHandleInformation(reinterpret_cast<HANDLE>(socket()), HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT));
}
void Session::reconnect_after_probe() {
    // winsock cleanup in the child can reset the inherited connection
    attach(state->proof.process);
}
void fake_pair(SOCKET& client, SOCKET& server) {
    Socket listener{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    addr.sin_port = htons(listen_local(listener.fd));
    client = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    CHECK(!connect(client, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)));
    server = next(listener.fd);
    share(GetCurrentProcessId(), client);
}
void send_bytes(SOCKET fd, const generated::Bytes& bytes, bool fragment) {
    if (!fragment) return send_all(fd, string(bytes.begin(), bytes.end()));
    for (const auto byte : bytes) send_all(fd, string(1, static_cast<char>(byte)));
}
generated::wire_header_2 read_frame(SOCKET fd, generated::Bytes& body, bool response) {
    const auto head = receive(fd, 32);
    generated::wire_header_2 h{};
    CHECK(v2::header({head.begin(), head.end()}, h, response));
    const auto data = receive(fd, h.payload_length);
    body.assign(data.begin(), data.end());
    return h;
}
void expect_closed(SOCKET fd) {
    char byte = 0;
    const auto n = recv(fd, &byte, 1, 0);
    CHECK(n == 0 || (n == SOCKET_ERROR && WSAGetLastError() == WSAECONNRESET));
}
}
#else
namespace {
void diagnostic(const fs::path& exe, const Child& child, const char* reason) {
    uint64_t created = 0;
    CHECK(process_time(child.process.value, created));
    const auto name = std::to_wstring(GetProcessId(child.process.value)) + L"-" + std::to_wstring(created);
    const auto path = exe.parent_path() / L"SentinelCore" / L"diagnostics" / (name + L".latest.json");
    string data;
    CHECK(storage::read_local_text(path.c_str(), data, 1048576, nullptr).ok());
    CHECK(data.find(string("\"tcp_startup\":\"") + reason + "\"") != string::npos);
}
void accepted(const Fixture& f, const fs::path& exe, const Socket& listener) {
    Child child;
    child.start(exe);
    Bridge bridge{f, child.process.value, {}, {}};
    for (const auto which : {Case::bad_key, Case::wrong_port, Case::good}) {
        Socket link{next(listener.fd)};
        bridge.exchange(link.fd, which);
        if (which == Case::good) publish(f.file, f.json('b', '5'));
    }
    Socket link{next(listener.fd)};
    bridge.exchange(link.fd, Case::rotated);
    send_all(link.fd, "x");
    child.shutdown();
    diagnostic(exe, child, "authenticated");
}
void refused(const Fixture& f, const fs::path& exe, const char* reason, SOCKET listener = INVALID_SOCKET) {
    Child child;
    child.start(exe, L"refused");
    if (listener != INVALID_SOCKET) {
        Socket link{next(listener)};
        Bridge bridge{f, child.process.value, {}, {}};
        bridge.exchange(link.fd, Case::replay);
    }
    child.shutdown();
    diagnostic(exe, child, reason);
}
void scenario(const fs::path& root, const fs::path& exe) {
    Fixture f;
    f.prepare(root);
    Socket listener{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
    f.port = listen_local(listener.fd);
    discovery(f);
    auto wrong = f.json();
    wrong.at(wrong.find(f.control)) = f.control.front() == '0' ? '1' : '0';
    publish(f.file, wrong);
    refused(f, exe, "control_mismatch");
    wrong = f.json();
    wrong.at(wrong.find(string(32, '1'))) = '2';
    publish(f.file, wrong);
    refused(f, exe, "control_mismatch");
    CHECK(fs::remove(f.file));
    { Child child; child.start(exe, L"disabled"); child.shutdown(); }
    publish(f.file, "{}");
    { Child child; child.start(exe, L"disabled"); child.shutdown(); }
    {
        Socket silent{::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP)};
        auto waiting = f;
        waiting.port = listen_local(silent.fd);
        publish(f.file, waiting.json());
        refused(waiting, exe, "startup_window_missed");
    }
    publish(f.file, f.json());
    {
        Child child;
        child.start(exe, L"cancel");
        Socket link{next(listener.fd)};
        send_all(link.fd, "D");
        child.shutdown();
    }
    accepted(f, exe, listener);
    publish(f.file, f.json());
    refused(f, exe, "run_replayed", listener.fd);
    publish(root / L"sentinel-prelaunch.txt", "invalid-fixture\n");
    { Child child; child.start(exe, L"invalid"); child.shutdown(); }
}
void gates() {
    using Gate = save::StartupGate;
    using State = Gate::State;
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr));
    CHECK(stop);
    for (auto expected : {State::ready, State::failed, State::cancelled, State::missed}) {
        Gate gate;
        CHECK(gate.arm(expected == State::ready || expected == State::missed ? 25 : 2000));
        auto root = std::async(std::launch::async, [&] { return gate.wait().state; });
        auto worker = std::async(expected == State::missed ? std::launch::deferred : std::launch::async,
                                 [&] { return gate.authenticated(); });
        if (expected != State::missed) {
            CHECK(gate.await_proof(stop.value));
            if (expected == State::ready) Sleep(100);
            Gate::Completion finish(gate);
            if (expected == State::ready) finish.ready();
            if (expected == State::cancelled) gate.cancel();
        }
        CHECK(root.wait_for(std::chrono::seconds(1)) == std::future_status::ready);
        CHECK(root.get() == expected);
        CHECK(worker.get() == (expected == State::ready));
        { Gate::Completion late(gate); late.ready(); }
        CHECK(gate.wait().state == expected && !gate.waiting());
    }
}
sc_save_admission_snapshot admission() {
    sc_save_admission_snapshot s{};
    CHECK(sc_save_admission_inspect(SC_SAVE_ADMISSION_ABI_VERSION, sizeof(s), &s) == SC_OK);
    return s;
}
void inactive(bool invalid) {
    const auto s = admission();
    CHECK(s.state == static_cast<uint32_t>(invalid ? SC_SAVE_SESSION_REJECTED : SC_SAVE_SESSION_DISABLED));
    CHECK(s.fault == (invalid ? 1u : 0u) && !s.namespace_id[0] && !s.flags && !s.prepared_routes);
}
int host(const wchar_t* event, std::wstring_view expected) {
    Handle stop(OpenEventW(SYNCHRONIZE, FALSE, event));
    CHECK(stop);
    CHECK(sc_initialize(SC_ABI_VERSION, 0) == SC_OK);
    CHECK(WaitForSingleObject(stop.value, 20000) == WAIT_OBJECT_0);
    if (expected == L"disabled") inactive(false);
    else if (expected == L"invalid") inactive(true);
    else if (expected == L"refused") {
        const auto end = GetTickCount64() + 15000;
        while (admission().state == SC_SAVE_SESSION_DISABLED && GetTickCount64() < end) Sleep(10);
        const auto s = admission();
        CHECK(s.state == SC_SAVE_SESSION_REJECTED && !s.namespace_id[0] && !s.flags && !s.prepared_routes);
    } else if (expected == L"prepared") {
        const auto s = admission();
        CHECK(s.state == SC_SAVE_SESSION_PREPARED && s.namespace_id[0] && !s.fault);
    }
    if (expected == L"prepared") CHECK(sc_shutdown() == SC_UNLOAD_RETAINED);
    else CHECK(sc_shutdown() == SC_OK);
    return 0;
}
}
int wmain(int argc, wchar_t** argv) {
    try {
        if (argc == 4 && std::wstring_view(argv[1]) == L"--child") return host(argv[2], argv[3]);
        gates();
        CHECK(argc == 2);
        WSADATA data{};
        CHECK(WSAStartup(MAKEWORD(2, 2), &data) == 0);
        const auto root = fs::canonical(fs::temp_directory_path()) / ("tcp-" + std::to_string(GetCurrentProcessId()));
        CHECK(fs::create_directory(root));
        const auto exe = root / L"host.exe";
        CHECK(fs::copy_file(argv[0], exe));
        CHECK(fs::copy_file(argv[1], root / fs::path(argv[1]).filename()));
        scenario(root, exe);
        fs::remove_all(root);
        WSACleanup();
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "tcp: %s\n", error.what());
        return 1;
    }
}
#endif
