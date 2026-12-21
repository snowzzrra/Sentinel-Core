/*
auth v1, network byte order, offsets relative to each payload, hex fields decoded
message          type  bytes  offset field[bytes]
header             -     12  0 DEAP[4], 4 auth_version:u16=1, 6 type:u16, 8 payload_length:u32
CHALLENGE          1     68  0 wire:u16=2, 2 port:u16, 4 run_id[16], 20 publication_id[16]
                            36 bridge_nonce[32]
CORE_AUTH          2    228  0 core_nonce[32], 32 namespace[32], 64 control_sha256[32]
                            96 core_version[32] ASCII zero-padded, 128 core_build_id[32]
                           160 pid:u32, 164 process_created:u64 FILETIME, 172 instance_id[16]
                           188 lifecycle_generation:u64, 196 core_proof[32]
BRIDGE_AUTH        3     64  0 authorized_run_id[16], 16 connection_id[16], 32 bridge_proof[32]
AUTH_FINISH        4     32  0 finish_proof[32]
T = DEAP || auth_version:u16 || CHALLENGE payload || CORE_AUTH payload[0:196]
core_proof   = HMAC-SHA256(K, "doom-eap/core/v1" || T)
bridge_proof = HMAC-SHA256(K, "doom-eap/bridge/v1" || T || core_proof || connection_id)
finish_proof = HMAC-SHA256(K, "doom-eap/finish/v1" || T || core_proof || bridge_proof || connection_id)
*/
#include <winsock2.h>
#include <ws2tcpip.h>
#include <bcrypt.h>
#include "inspection_tcp.h"
#include "inspection_server.h"
#include "inspection_stream.h"
#include "native_runtime.h"
#include "prelaunch.h"
#include "save_startup_gate.h"
#include <ctime>

namespace sentinel::tcp {
namespace {
using generated::Bytes;
struct Link final : v2::Stream {
    HANDLE stop;
    Handle ready{CreateEventW(nullptr, TRUE, FALSE, nullptr)};
    SOCKET fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    explicit Link(HANDLE event) : stop(event) {}
    ~Link() override { if (fd != INVALID_SOCKET) closesocket(fd); }

    DWORD wait(uint64_t end, WSANETWORKEVENTS& events) {
        HANDLE handles[]{stop, ready.value};
        const auto result = WaitForMultipleObjects(2, handles, FALSE, remaining(end));
        if (result == WAIT_TIMEOUT) return ERROR_TIMEOUT;
        if (result != WAIT_OBJECT_0 + 1) return ERROR_OPERATION_ABORTED;
        if (WSAEnumNetworkEvents(fd, ready.value, &events)) return ERROR_CONNECTION_ABORTED;
        return ERROR_SUCCESS;
    }
    bool open(uint16_t port) {
        if (fd == INVALID_SOCKET || !ready) return false;
        const int one = 1;
        if (setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one), sizeof(one))) return false;
        if (WSAEventSelect(fd, ready.value, FD_CONNECT | FD_READ | FD_WRITE | FD_CLOSE)) return false;
        sockaddr_in address{};
        address.sin_family = AF_INET;
        address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
        address.sin_port = htons(port);
        const auto end = GetTickCount64() + 500;
        if (!::connect(fd, reinterpret_cast<sockaddr*>(&address), sizeof(address))) return true;
        if (WSAGetLastError() != WSAEWOULDBLOCK) return false;
        WSANETWORKEVENTS events{};
        return !wait(end, events) && (events.lNetworkEvents & FD_CONNECT) &&
               !events.iErrorCode[FD_CONNECT_BIT] && remaining(end);
    }
    DWORD transfer(bool write, void* data, DWORD size, DWORD& count, DWORD timeout) override {
        count = 0;
        const auto end = GetTickCount64() + (timeout == INFINITE ? 3000u : timeout);
        const auto n = static_cast<int>(std::min<DWORD>(size, INT_MAX));
        auto* bytes = static_cast<char*>(data);
        while (remaining(end)) {
            if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) return ERROR_OPERATION_ABORTED;
            const int done = write ? send(fd, bytes, n, 0) : recv(fd, bytes, n, 0);
            if (done > 0) { count = static_cast<DWORD>(done); return ERROR_SUCCESS; }
            if (!done || WSAGetLastError() != WSAEWOULDBLOCK) return ERROR_CONNECTION_ABORTED;
            WSANETWORKEVENTS events{};
            if (const auto error = wait(end, events)) return error;
            if ((events.lNetworkEvents & FD_CLOSE) && !(events.lNetworkEvents & FD_READ)) return ERROR_CONNECTION_ABORTED;
        }
        return ERROR_TIMEOUT;
    }
};

template<class Range> void append(Bytes& dst, const Range& src) {
    dst.insert(dst.end(), src.begin(), src.end());
}
void integer(Bytes& dst, uint64_t value, unsigned width) {
    while (width) dst.push_back(static_cast<uint8_t>(value >> (8 * --width)));
}
bool packet(v2::Stream& io, uint64_t end, bool write, uint16_t type, Bytes& body) {
    Bytes header{'D', 'E', 'A', 'P', 0, 1};
    integer(header, type, 2);
    integer(header, body.size(), 4);
    auto actual = header;
    if (io.exact(write, actual.data(), 12, end) || actual != header) return false;
    return !io.exact(write, body.data(), static_cast<DWORD>(body.size()), end) && remaining(end);
}
bool mac(Digest& key, std::string_view label, const Bytes& t, Digest& out) {
    Bytes input(label.begin(), label.end());
    append(input, t);
    BCRYPT_ALG_HANDLE alg = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    if (BCryptOpenAlgorithmProvider(&alg, BCRYPT_SHA256_ALGORITHM, nullptr, BCRYPT_ALG_HANDLE_HMAC_FLAG) < 0) return false;
    const bool ok = BCryptCreateHash(alg, &hash, nullptr, 0, key.data(), 32, 0) >= 0 &&
        BCryptHashData(hash, input.data(), static_cast<ULONG>(input.size()), 0) >= 0 &&
        BCryptFinishHash(hash, out.data(), 32, 0) >= 0;
    if (hash) BCryptDestroyHash(hash);
    BCryptCloseAlgorithmProvider(alg, 0);
    return ok;
}
bool equal_proof(const Digest& proof, const uint8_t* bytes) {
    volatile unsigned difference = 0;
    for (size_t i = 0; i < proof.size(); ++i) difference |= proof[i] ^ bytes[i];
    return difference == 0;
}

struct Binding {
    Id run{}, previous{};
    Digest room{}, control{}, build{};
    bool matches(const Publication& p) const {
        return run == p.run && room == p.room && control == p.control && build == p.build;
    }
};
using save::startup_gate;
using State = save::StartupGate::State;

bool bind_local(Binding& b, const Snapshot& core) {
    const auto& control = prelaunch::tcp_control();
    return unhex(control.run, b.run.data(), 16) && unhex(control.hash, b.control.data(), 32) &&
        unhex(control.room, b.room.data(), 32) && unhex(core.core.build_id, b.build.data(), 32);
}
Bytes core_fields(const Binding& b, const Snapshot& core) {
    Bytes fields(32);
    if (BCryptGenRandom(nullptr, fields.data(), 32, BCRYPT_USE_SYSTEM_PREFERRED_RNG) < 0) return {};
    append(fields, b.room);
    append(fields, b.control);
    static_assert(sizeof(core.core.version) == 32);
    fields.insert(fields.end(), core.core.version, core.core.version + 32);
    append(fields, b.build);
    integer(fields, core.pid, 4);
    integer(fields, core.process_created, 8);
    append(fields, core.instance);
    integer(fields, native::inspect().scope.lifecycle_generation, 8);
    return fields;
}
bool challenge(v2::Stream& io, uint64_t end, const Publication& p, Bytes& t) {
    Bytes expected;
    integer(expected, wire_version, 2);
    integer(expected, p.port, 2);
    append(expected, p.run);
    append(expected, p.publication);
    Bytes body(68);
    if (!packet(io, end, false, 1, body) || !std::equal(expected.begin(), expected.end(), body.begin())) return false;
    append(t, body);
    return true;
}
bool finish(v2::Stream& io, uint64_t end, Binding& b, Publication& p, Bytes& t) {
    Bytes reply(64);
    if (!packet(io, end, false, 3, reply) || !std::equal(b.run.begin(), b.run.end(), reply.begin())) return false;
    Id id{};
    std::copy_n(reply.begin() + 16, 16, id.begin());
    if (id == b.previous) return false;
    Bytes check = t;
    append(check, id);
    Digest bridge{}, proof{};
    if (!mac(p.key, "doom-eap/bridge/v1", check, bridge) || !equal_proof(bridge, reply.data() + 32)) return false;
    append(t, bridge);
    append(t, id);
    const auto now = std::time(nullptr);
    if (now < 0 || now >= p.expires || !mac(p.key, "doom-eap/finish/v1", t, proof)) return false;
    Bytes body(proof.begin(), proof.end());
    if (!packet(io, end, true, 4, body)) return false;
    b.previous = id;
    return true;
}
bool authenticate(Link& io, Binding& b, const Snapshot& core, Publication& p, bool initial) {
    if (!discover(p)) return false;
    if (!b.matches(p)) {
        if (initial) startup_gate.fail(State::mismatch);
        return false;
    }
    if (!io.open(p.port)) return false;
    auto end = GetTickCount64() + 2000;
    if (initial) end = std::min<uint64_t>(end, startup_gate.deadline());
    Bytes t{'D', 'E', 'A', 'P', 0, 1};
    if (!challenge(io, end, p, t)) return false;
    auto fields = core_fields(b, core);
    if (fields.size() != 196) return false;
    append(t, fields);
    Digest proof{};
    if (!mac(p.key, "doom-eap/core/v1", t, proof)) return false;
    append(t, proof);
    append(fields, proof);
    return packet(io, end, true, 2, fields) && finish(io, end, b, p, t);
}
bool admit(const Publication& p, const Snapshot& core) {
    if (!prelaunch::control_matches()) { startup_gate.fail(State::mismatch); return false; }
    if (!startup_gate.pending()) return false;
    const auto& control = prelaunch::tcp_control();
    const auto result = storage::consume_run(p.directory, control.run, control.hash, core.instance);
    if (!result.ok()) {
        const auto error = result.win32_error;
        startup_gate.fail(error == ERROR_FILE_EXISTS || error == ERROR_ALREADY_EXISTS ? State::replay : State::failed);
        return false;
    }
    return startup_gate.authenticated();
}
bool attempt(HANDLE stop, Binding& binding, const Snapshot& core) {
    Link io(stop);
    {
        Publication p;
        const bool initial = startup_gate.outcome() != State::ready;
        if (!authenticate(io, binding, core, p, initial)) return false;
        if (initial && !admit(p, core)) return false;
    }
    if (WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) return false;
    struct Cancel { ~Cancel() { native::cancel_remote(); } } cancel;
    serve_v2_client(io, PeerAuth::verified);
    return true;
}
void reconnect(HANDLE stop) {
    const auto core = current_snapshot();
    Binding binding;
    if (!startup_gate.pending() || !bind_local(binding, core)) { startup_gate.fail(); return; }
    DWORD delay = 250;
    while (WaitForSingleObject(stop, 0) == WAIT_TIMEOUT) {
        if (!startup_gate.pending() && startup_gate.outcome() != State::ready) return;
        if (attempt(stop, binding, core)) delay = 250;
        if (WaitForSingleObject(stop, delay) != WAIT_TIMEOUT) break;
        delay = std::min<DWORD>(2000, delay * 2);
    }
}
}
DWORD WINAPI run(void* stop) {
    struct Abort { ~Abort() { startup_gate.fail(); } } abort_startup;
    WSADATA data{};
    const int error = WSAStartup(MAKEWORD(2, 2), &data);
    if (error) { inspection_failed(static_cast<DWORD>(error)); return 1; }
    try { reconnect(stop); }
    catch (...) { WSACleanup(); inspection_failed(ERROR_UNHANDLED_EXCEPTION); return 1; }
    WSACleanup();
    return 0;
}
}
