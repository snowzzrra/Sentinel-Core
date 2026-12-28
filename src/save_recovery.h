// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#pragma once
#include "save_storage.h"
#include "engine_observer.h"

namespace sentinel::save {
class Session;
// Supported native RemoteStorage interface, acquired for the SAME HSteamUser
// as the game context. Never a physical-filesystem or foreign-user adapter.
constexpr const char* recovery_provider = "Steam/782330/ISteamRemoteStorage014";
using SteamOwner = uint64_t (*)(uintptr_t remote);
uint64_t current_steam_owner(uintptr_t remote);
struct RecoveryTransport {
    uintptr_t remote = 0;
    SteamOwner owner = nullptr;
    bool (*write)(uintptr_t,const char*,const void*,int32_t) = nullptr;
    int32_t (*read)(uintptr_t,const char*,void*,int32_t) = nullptr;
    bool (*exists)(uintptr_t,const char*) = nullptr;
    int32_t (*size)(uintptr_t,const char*) = nullptr;
    int32_t (*count)(uintptr_t) = nullptr;
    const char* (*name)(uintptr_t,int32_t,int32_t*) = nullptr;
    std::wstring app_directory;
};
struct RemoteEntry {
    std::string name;
    int32_t size, index;
};
struct RemoteFailure {
    const char* predicate = nullptr;
    std::string file;
    int32_t index = -1, count = -1;
    uint32_t win32_error = 0;
    int64_t expected = -1, actual = -1;
    bool io(const storage::Result& result, const std::string& key);
    bool fail(const char* check, std::string_view key, int64_t wanted = -1, int64_t got = -1);
};
std::wstring steam_app_directory(uintptr_t remote);
bool read_remote_inventory(const RecoveryTransport&, const std::string& prefix, uint64_t deadline,
                           bool live, std::vector<RemoteEntry>& files, RemoteFailure& failure);
enum class RecoveryState { missing_incomplete, same, older, newer, corrupt_unknown, conflict, unavailable };
struct RecoveryResult {
    bool complete = false, mutated = false, record_cleared = false;
    bool external_payload_change = false;
    unsigned preserved_auxiliaries = 0;
    RecoveryState state = RecoveryState::unavailable;
    const char* reason = "not_requested";
    std::wstring quarantine;
    RemoteFailure inventory;
};
// unfinished journals block import until startup recovery verifies the provider
bool recovery_clear(storage::Namespace&,bool* cleared=nullptr);
bool snapshot_campaign_files(const RecoveryTransport&, const std::string& directory, storage::TransportMetadata&);
RecoveryResult recover_campaign(storage::Namespace&, const storage::Descriptor&, const RecoveryTransport&);
RecoveryResult recover_checkpoint(storage::Namespace&, const storage::Descriptor&, const RecoveryTransport&);
}
