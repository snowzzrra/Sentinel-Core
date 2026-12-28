// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <array>
#include <vector>

namespace sentinel::storage {
// explicit synthetic fixture identity, independent of product/protocol/process versions
struct Identity {
    std::string seed;
    std::optional<uint32_t> team;
    std::optional<uint32_t> slot;
    std::string generation_fingerprint;
};
enum class CampaignIntent { none, create, resume, recover };
struct CampaignOptions {
    CampaignIntent intent = CampaignIntent::none;
    uint32_t difficulty = 4;
    std::string recovery_basename; // explicit kept transport archive; never latest
    bool restart_stage = false;
    bool unified = true;
};
struct Descriptor { Identity identity; std::wstring root; CampaignOptions campaign; };
enum class Outcome {
    ok, storage_prepared, storage_reopened, offline_backup_complete,
    invalid_descriptor, invalid_identity, invalid_root, unsafe_path,
    identity_mismatch, unsupported_manifest, corrupt_manifest,
    namespace_missing, interrupted_preparation, ownership_conflict, io_error, limit_exceeded,
    transport_backup_complete, payload_mismatch
};
struct Result {
    Outcome outcome = Outcome::ok;
    uint32_t win32_error = 0;
    bool ok() const;
};
const char* outcome_name(Outcome outcome);
Result digest(std::string_view input, std::string& output);
struct Metadata {
    std::string namespace_id;
    std::wstring path;
    uint32_t schema = 1;
    // preparation proves local metadata only. this component can't attach a native writer
    bool native_attached = false;
    std::string native_root;
};
struct Backup {
    // Unique backup-attempt directory. A complete flushed receipt, not its name,
    // establishes completion. Also identifies retained partial output on failure.
    std::wstring path;
    uint32_t files = 0;
    uint64_t bytes = 0;
};
struct TransportFile {
    std::string name; // native relative name, never a local output path
    uint32_t size = 0;
    std::array<unsigned char, 32> sha256{};
};
struct TransportMetadata {
    std::string directory;
    uint32_t process_id = 0;
    uint64_t process_created = 0, operation_id = 0;
    std::vector<TransportFile> files;
    uint64_t steam_user = 0;
    std::string provider, contract, checkpoint;
    bool quarantine = false;
    bool automatic = false;
};
enum class CheckpointState { missing, confirmed, interrupted, receipt_ready, conflict, invalid, identity_mismatch, unsupported };
enum class CheckpointRecovery { none, pending, restored, promoted };
struct CheckpointRecord {
    uint64_t number = 0;
    uint32_t subtype = 1;
    uint32_t stage_id = 0;
    std::string map;
    std::vector<TransportFile> files;
    bool master_checkpoint = false;
};
struct CheckpointPlan {
    CheckpointState state = CheckpointState::missing;
    bool ab = false;
    char side = 0;
    uint64_t checkpoint = 0;
    std::string archive;
    std::string text, commit_hash, pending_hash, receipt_hash;
    uint64_t steam_user = 0;
    char previous_side = 0;
    std::string previous_archive;
    bool committed = false;
    bool interrupted_write = false;
    CheckpointRecovery recovery = CheckpointRecovery::none;
    std::string recovery_id;
};
struct CheckpointWrite {
    char side = 0;
    uint64_t number = 0;
    std::string prefix, pending_hash, receipt_hash;
};
const char* checkpoint_state_name(CheckpointState);
std::string checkpoint_contract(const Descriptor&, const std::string& namespace_id);
Result parse_checkpoint(std::string_view text, std::string_view contract, std::string_view directory, CheckpointRecord&);
// The native adapter owns the immutable streams for the entire synchronous call.
// Storage verifies the written bytes; native completion proof belongs to the adapter.
using ReadTransport = bool (*)(void*, size_t file, uint32_t offset, char*, uint32_t count);
class TransportArchive final {
public:
    ~TransportArchive();
    const TransportMetadata& metadata() const;
    Result read(size_t file, uint32_t offset, char*, uint32_t count);
private:
    struct Impl;
    explicit TransportArchive(std::unique_ptr<Impl>);
    std::unique_ptr<Impl> impl_;
    friend class Namespace;
};

// <=2048 bytes; ordered LF-terminated UTF-8 fields, no BOM/unknown/duplicate fields:
// sentinel-test-session-v3\nseed_hex=<lowercase UTF-8 hex>\nteam=<canonical decimal>\n
// slot=<positive canonical decimal>\ngeneration_fingerprint=<64 lowercase hex>\n
// slot_data_revision=0.7.0\nsession_mod_contract_revision=2\n
// provenance=synthetic-fixture\nroot=<existing absolute local Windows directory>\n
Result parse_descriptor(std::string_view text, Descriptor& descriptor);
// shares the probe's limited, pinned, local-file reader with prelaunch admission
Result read_descriptor_file(const wchar_t* filename, Descriptor& descriptor);
Result read_control_text(const wchar_t* filename, std::string& text);
Result read_local_text(const wchar_t* filename, std::string& text, uint32_t limit, bool (*verify)(void*));
Result read_checked_text(const wchar_t* filename, std::string& text, uint32_t limit,
                         const std::function<bool(void*)>& verify);
Result consume_run(const std::wstring& directory, const std::string& run, const std::string& hash,
                   const std::array<uint8_t, 16>& instance);
struct SteamFile { std::string name; int64_t size; };
Result read_steam_cache(const std::wstring& app, std::string& bytes);
Result list_steam_files(const std::wstring& directory, uint64_t deadline, std::vector<SteamFile>& files, std::string& failed);
Result namespace_id(const Identity& identity, std::string& id);

class Namespace final {
public:
    ~Namespace();
    Namespace(const Namespace&) = delete;
    Namespace& operator=(const Namespace&) = delete;
    const Metadata& metadata() const;
    // Requires this lifetime's exclusive namespace lease. No native writer can be
    // attached through this API; external writers must be stopped before opening it.
    // Copies a bounded, pinned offline file set, flushes files, then publishes a
    // create-only completion receipt after all payloads. Missing/malformed receipt
    // means incomplete. No rename, native completion or power-loss atomicity claim.
    // Root-level backup.receipt names (case-insensitive, file or directory) are
    // rejected from source payload before output creation; they cannot be imported.
    Result backup_offline(Backup& backup);
    // automatic archives are registered for pruning after commit; the manifest is written last
    Result backup_transport(const TransportMetadata&, ReadTransport, void* source, Backup&);
    // Exact, bounded complete manifest and payload hashes; pins directories and
    // payload handles through later reads. Accepts only a generated basename.
    Result reopen_transport(std::wstring_view basename, std::unique_ptr<TransportArchive>&);
    // Owned namespace only, under its retained exclusive lease. Contract is
    // create-only; checkpoint publication is flushed and rejects partial data on
    // reopen. This is continuity metadata, never native payload or an archive.
    Result campaign_record(bool checkpoint, std::string& text) const;
    Result publish_campaign_record(bool checkpoint, std::string_view text, bool create);
    Result restart_record(bool confirmed, std::string& text) const;
    Result publish_restart_record(bool confirmed, std::string_view text);
    Result clear_restart_records();
    Result master_launch_record(std::string& text) const;
    Result publish_master_launch(std::string_view text);
    Result clear_master_launch();
    Result checkpoint_plan(const Descriptor&, CheckpointPlan&);
    Result begin_checkpoint(const Descriptor&, uint64_t steam_user, CheckpointWrite&);
    Result stage_checkpoint(CheckpointWrite&, std::wstring_view archive);
    Result receipt_checkpoint(CheckpointWrite&);
    Result commit_checkpoint(const CheckpointWrite&);
    Result activate_checkpoints(std::string_view legacy = {});
    Result checkpoint_record(char side, const wchar_t* suffix, std::string&) const;
    Result write_checkpoint_record(char side, const wchar_t* suffix, std::string_view);
    Result discard_checkpoint(char side);
    Result prune_checkpoints();
    Result recovery_record(bool complete, std::string& text) const;
    Result publish_recovery_record(bool complete, std::string_view text, bool replace = false);
    Result clear_recovery_records();
private:
    struct Impl;
    explicit Namespace(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
    friend Result prepare(const Descriptor&, std::unique_ptr<Namespace>&);
    friend Result reopen(const Descriptor&, std::unique_ptr<Namespace>&);
};

// Root must already exist. New namespace creation is explicit; incomplete/unknown
// existing namespaces are never initialized, imported, reset, or repaired.
Result prepare(const Descriptor& descriptor, std::unique_ptr<Namespace>& result);
Result reopen(const Descriptor& descriptor, std::unique_ptr<Namespace>& result);
// read-only: takes an existing lease without creating/modifying files; can report busy
Result inspect(const Descriptor& descriptor, Metadata& metadata);
} // namespace sentinel::storage
