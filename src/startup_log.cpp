#include "startup_log.h"
#include "inspection_tcp.h"
#include "save_session.h"
#include "save_startup_gate.h"
#include "prelaunch.h"
#include "special.h"
#include "arsenal.h"
#include "inventory.h"
#include "runes.h"
#include "weapon_points.h"
#include "deathlink.h"
#include "combat_native.h"
#include "encounter_recovery.h"
#include "expanded_native.h"
#include "commands_native.h"
#include <filesystem>
#include <windows.h>
#include <string>
#include <string_view>
#include <cstdio>
#include <cstdarg>
#include <deque>
#include <algorithm>
#include <stdexcept>
namespace sentinel::startup_log {
namespace {
std::string private_hex(const std::string& input);
std::string startup_route(const save::UnroutedTrace& t) {
    const auto flag=[](bool value){return value?"true":"false";};
    std::string stack;
    for (size_t i=0;i<t.stack_rvas.size();++i)
        stack+=",\"stack_rva_"+std::to_string(i)+"\":"+std::to_string(t.stack_rvas[i]);
    return std::string("{\"at_ms\":")+std::to_string(t.at_ms)+",\"adapter\":\""+t.route+
        "\",\"operation\":\""+t.operation+"\",\"session_state\":"+std::to_string(static_cast<uint32_t>(t.state))+
        ",\"native_phase\":\""+(t.startup_entered?"root_entered":"before_root_observation")+"\",\"startup_entered\":"+flag(t.startup_entered)+
        ",\"root_qualified\":"+flag(t.root_qualified)+",\"manager_available\":"+flag(t.manager!=0)+
        ",\"provider_available\":"+flag(t.provider!=0)+",\"native_user_available\":"+flag(t.identity!=0)+
        ",\"delegated_account_query\":"+flag(t.delegated_account_query)+",\"caller_class\":\""+(t.caller?"native_return_address_retained":"unavailable")+
        "\",\"caller_rva\":"+std::to_string(t.caller_rva)+",\"source_kind\":"+std::to_string(t.source.kind)+
        ",\"source_length\":"+std::to_string(t.source.length)+",\"source_step\":"+std::to_string(t.source.step)+
        ",\"source_read_reason\":"+std::to_string(t.source.reason)+",\"source_read_error\":"+std::to_string(t.source.error)+
        ",\"stack_count\":"+std::to_string(t.stack_count)+stack+",\"private\":{\"manager\":"+std::to_string(t.manager)+",\"provider\":"+std::to_string(t.provider)+
        ",\"native_user\":"+std::to_string(t.identity)+",\"caller\":"+std::to_string(t.caller)+",\"caller_rva\":"+std::to_string(t.caller_rva)+
        ",\"source\":"+std::to_string(t.source.data)+",\"source_name_hex\":\""+
        private_hex(std::string(t.source.name.data(),t.source.name.size()))+"\"}}";
}
std::string private_hex(const std::string& input) {
    constexpr char digits[]="0123456789abcdef"; std::string out;
    for (unsigned char c: input) { out+=digits[c>>4]; out+=digits[c&15]; } return out;
}
std::string parser_trace(const save::ParserObservation& p) {
    const auto flag=[](bool value){return value?"true":"false";};
    return std::string("{\"at_ms\":")+std::to_string(p.at_ms)+",\"source\":\""+p.source+"\",\"disposition\":\""+p.disposition+
        "\",\"session_state\":"+std::to_string(p.session_state)+",\"directory_read\":"+flag(p.directory_read)+
        ",\"prefix_read\":"+flag(p.prefix_read)+",\"native_completion\":"+flag(p.native_completion)+",\"exact_resume\":"+flag(p.exact_resume)+
        ",\"private\":{\"data\":"+std::to_string(p.data)+",\"caller\":"+std::to_string(p.caller)+
        ",\"directory_hex\":\""+private_hex(p.directory)+"\",\"prefix_hex\":\""+private_hex(p.prefix)+"\"}}";
}
SRWLOCK guard = SRWLOCK_INIT;
SRWLOCK darklord_guard = SRWLOCK_INIT;
std::wstring darklord_path;
std::string darklord_identity;
HANDLE file = INVALID_HANDLE_VALUE;
bool opened = false;
unsigned count = 0;
size_t history_bytes=0;
DWORD history_error=0,latest_error=0;
std::wstring latest_path,temporary_path,history_path;
uint64_t exported_use_sequence = 0, use_export_lost = 0, history_rotations = 0;
std::string last;
std::string last_change;
struct MapRecord { uint64_t sequence; std::string text; };
SRWLOCK map_guard = SRWLOCK_INIT;
std::deque<MapRecord> map_records[3];
uint64_t map_sequence = 0, latest_map_sequence = 0, history_map_sequence = 0;
std::string quoted(const char* text) {
    std::string out="\"";
    for (const auto* p=reinterpret_cast<const unsigned char*>(text);*p;++p) {
        if (*p=='"' || *p=='\\' || *p<32 || *p>=127) {
            char escaped[7]{}; std::snprintf(escaped,sizeof(escaped),"\\u%04x",static_cast<unsigned>(*p)); out+=escaped;
        } else out+=static_cast<char>(*p);
    }
    return out+'"';
}
static const std::vector<MapRecord>& map_history(uint64_t& sequence) {
    static uint64_t cached = 0;
    static std::vector<MapRecord> records;
    AcquireSRWLockShared(&map_guard);
    sequence = map_sequence;
    if (sequence == cached) { ReleaseSRWLockShared(&map_guard); return records; }
    try {
        records.clear();
        for (const auto& group : map_records) records.insert(records.end(), group.begin(), group.end());
    } catch (...) { ReleaseSRWLockShared(&map_guard); throw; }
    ReleaseSRWLockShared(&map_guard);
    std::sort(records.begin(), records.end(), [](const auto& a, const auto& b) { return a.sequence > b.sequence; });
    cached = sequence;
    return records;
}
static std::string with_map_history(const std::string& line, const std::vector<MapRecord>& records, uint64_t since) {
    std::string field;
    for (const auto& entry : records) {
        if (entry.sequence <= since) break;
        const auto item = quoted(entry.text.c_str());
        if (line.size() + field.size() + item.size() + 32 > 131072) break;
        field += (field.empty() ? "" : ",") + item;
    }
    if (field.empty()) return line;
    return line.substr(0, line.size()-2) + ",\"map_diagnostics\":[" + field + "]}\n";
}
std::string profile_step(const save::ProfileStep& s) {
    return "{\"first_ms\":" + std::to_string(s.first_ms) + ",\"changed_ms\":" + std::to_string(s.changed_ms) +
        ",\"elapsed_ms\":" + std::to_string(s.changed_ms - s.first_ms) + ",\"status\":" + std::to_string(static_cast<uint32_t>(s.status)) +
        ",\"predicate\":\"" + s.predicate + "\",\"native_attempted\":" + (s.native_attempted ? "true" : "false") +
        ",\"native_state\":" + std::to_string(s.native_state) + ",\"native_outcome\":" + std::to_string(s.native_outcome) +
        ",\"native_value\":" + std::to_string(s.native_value) +
        ",\"read_reason\":" + std::to_string(s.read.reason) + ",\"read_error\":" + std::to_string(s.read.error) +
        ",\"read_requested\":" + std::to_string(s.read.requested) + ",\"read_offset\":" + std::to_string(s.read.offset) +
        ",\"read_size\":" + std::to_string(s.read.size) + "}";
}
std::string recovery_history(const Snapshot& core) {
    std::string out = "[";
    for (const auto& attempt : recovery::queue().history()) {
        if (out.size() > 1) out += ",";
        const auto& c = attempt.context;
        out += "{\"request_id\":\"" + std::to_string(attempt.id) + "\",\"origin\":\"console\",\"build\":" + quoted(core.core.build_id) +
            ",\"namespace\":" + quoted(c.namespace_id.c_str()) + ",\"save\":" + quoted(c.save.c_str()) +
            ",\"map\":" + quoted(c.map.c_str()) + ",\"generation\":\"" + std::to_string(c.scope.lifecycle_generation) +
            "\",\"stamp\":\"" + std::to_string(attempt.stamp) + "\",\"managers\":[";
        bool first = true;
        for (const auto& manager : attempt.targets) {
            if (!first) out += ',';
            first = false;
            out += "{\"name\":" + quoted(manager.name.c_str()) + ",\"kind\":" + quoted(manager.kind.c_str()) + "}";
        }
        out += "],\"producers_stopped\":" + std::to_string(attempt.producers_stopped) +
            ",\"actors_killed\":" + std::to_string(attempt.actors_killed) +
            ",\"kills_suppressed\":" + std::to_string(attempt.kills_suppressed) +
            ",\"elapsed_ms\":" + std::to_string(attempt.elapsed) + ",\"wait\":" + quoted(attempt.wait.c_str()) +
            ",\"result\":" + quoted(recovery::message(attempt.outcome)) + "}";
    }
    return out + "]";
}
std::string b_event(const save::BEvent& e,const char* confirmed_map=nullptr) {
    if(!e.sequence) return "null";
    auto out="{\"sequence\":"+std::to_string(e.sequence)+",\"at_ms\":"+std::to_string(e.at_ms)+
        ",\"operation\":"+std::to_string(e.operation)+",\"thread\":"+std::to_string(e.thread)+
        ",\"stage\":"+quoted(save::b_stage_names[static_cast<size_t>(e.stage)])+",\"status\":"+
        std::to_string(static_cast<uint32_t>(e.status))+",\"predicate\":"+quoted(e.predicate)+",\"facts\":{";
    bool first=true;
    for(const auto& fact:e.facts) if(fact.key) { if(!first) out+=','; first=false; out+=quoted(fact.key)+":"+std::to_string(fact.value); }
    out+="}";
    if (!e.remote_file.empty()) out+=",\"remote_file\":"+quoted(e.remote_file.c_str());
    if (confirmed_map) out+=",\"confirmed_map\":"+quoted(confirmed_map);
    return out+",\"private\":{\"source\":"+std::to_string(e.source)+"}}";
}
std::string b_trace(const save::BSnapshot& s) {
    auto out="{\"sequence\":"+std::to_string(s.sequence)+",\"first_failure\":"+b_event(s.first_failure)+",\"stages\":{";
    for(size_t i=0;i<s.stages.size();++i) {
        if(i) out+=',';
        const auto* map=i==static_cast<size_t>(save::BStage::continue_selection) ? s.confirmed_map.data() : nullptr;
        out+=quoted(save::b_stage_names[i])+":"+b_event(s.stages[i],map);
    }
    out+="},\"dispatched_jobs\":[";
    const auto first_job=s.dispatch_count-std::min<uint64_t>(s.dispatch_count,s.dispatched_jobs.size());
    for (uint64_t i=first_job;i<s.dispatch_count;++i) {
        if (i!=first_job) out+=',';
        out+=b_event(s.dispatched_jobs[i%s.dispatched_jobs.size()]);
    }
    return out+"]}";
}
static bool cost_stage(save::BStage stage) {
    using save::BStage;
    switch (stage) {
    case BStage::native_frame_cost: case BStage::native_frame_parts: case BStage::enemy_runtime:
    case BStage::enemy_motion_cost: case BStage::enemy_wait_cost: case BStage::hud_score_frame:
    case BStage::weapon_hud_cost:
        return true;
    default:
        return false;
    }
}
static bool counter_stage(const save::BEvent& e) {
    if (e.stage == save::BStage::chainsaw_state) return e.status == save::BStatus::entered;
    const std::string_view predicate(e.predicate);
    if (predicate == "input_gate" || predicate == "input_latch")
        return e.status == save::BStatus::pending || e.status == save::BStatus::succeeded;
    return e.status == save::BStatus::succeeded &&
        (predicate == "hud_projection_clips_applied" || predicate == "hud_native_keycaps_applied");
}
static bool transient_fact(std::string_view key) {
    return key == "calls" || key == "callback_thread" || key == "glyph_tl" || key == "glyph_br" ||
        key == "latched" || key == "enabled" || key == "flags_1606b";
}
static void clear_counters(save::BEvent& e) {
    const std::string_view predicate(e.predicate);
    if (predicate == "input_gate" || predicate == "input_latch") e.status = save::BStatus::succeeded;
    for (auto& fact : e.facts) {
        if (fact.key && transient_fact(fact.key)) fact.value = 0;
    }
}
static std::string trace_changes(save::BSnapshot& trace) {
    trace.sequence = 0;
    for (auto& e : trace.stages) {
        if (!e.sequence) continue;
        if (cost_stage(e.stage) && e.status == save::BStatus::succeeded) e.facts = {};
        else if (counter_stage(e)) clear_counters(e);
        else continue;
        e.sequence = 1;
        e.at_ms = e.thread = 0;
    }
    return b_trace(trace);
}

std::string special_use_history(const special::UseHistory& s, uint64_t after = 0) {
    auto out = "{\"sequence\":" + std::to_string(s.sequence) +
        ",\"overwritten\":" + std::to_string(s.overwritten) +
        ",\"lock_dropped\":" + std::to_string(s.lock_dropped) +
        ",\"attempt\":" + std::to_string(s.attempt) +
        ",\"attempt_active\":" + (s.attempt_active ? "true" : "false") +
        ",\"idle_queries\":" + std::to_string(s.idle_queries) +
        ",\"coalesced\":" + std::to_string(s.coalesced) +
        ",\"first_failure\":" + b_event(s.first_failure) + ",\"events\":[";
    bool first = true;
    for (uint32_t i = 0; i < s.count; ++i) {
        const auto& e = s.events[(s.sequence - s.count + i) % s.events.size()];
        if (e.sequence <= after) continue;
        if (!first) out += ',';
        first = false;
        out += b_event(e);
    }
    return out + "]}";
}
std::string refill_history(const special::RefillHistory& history) {
    auto out = "{\"sequence\":" + std::to_string(history.sequence) + ",\"pools\":[";
    for (uint32_t i = 0; i < history.count; ++i) {
        if (i) out += ',';
        const auto& pool = history.pools[(history.sequence - history.count + i) % history.pools.size()];
        out += "{\"weapon\":" + quoted(pool.weapon) + ",\"declaration\":" + quoted(pool.declaration) +
            ",\"weapon_decl\":" + std::to_string(pool.weapon_decl) + ",\"list_decl\":" + std::to_string(pool.list_decl) +
            ",\"list_source\":" + std::to_string(pool.list_source) + ",\"ammo_decl\":" + std::to_string(pool.ammo_decl) +
            ",\"quantity_before\":" + std::to_string(pool.quantity_before) + ",\"quantity_after\":" + std::to_string(pool.quantity_after) +
            ",\"capacity_before\":" + std::to_string(pool.capacity_before) + ",\"capacity_after\":" + std::to_string(pool.capacity_after) +
            ",\"capacity_known\":" + (pool.capacity_before != UINT32_MAX && pool.capacity_after != UINT32_MAX ? "true" : "false") +
            ",\"writer_result\":" + std::to_string(pool.writer_result) + ",\"step\":" + quoted(pool.step) +
            ",\"writer_result_known\":" + (pool.writer_result_known ? "true" : "false") +
            ",\"error\":" + std::to_string(pool.error) + "}";
    }
    return out + "]}";
}
bool publish_latest(const std::string& line) {
    const auto output=CreateFileW(temporary_path.c_str(),GENERIC_WRITE,0,nullptr,CREATE_ALWAYS,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(output==INVALID_HANDLE_VALUE) { latest_error=GetLastError(); return false; }
    DWORD written=0;
    const bool complete=WriteFile(output,line.data(),static_cast<DWORD>(line.size()),&written,nullptr) && written==line.size() && FlushFileBuffers(output);
    if(!complete) latest_error=GetLastError();
    CloseHandle(output);
    if(!complete) return false;
    if(!MoveFileExW(temporary_path.c_str(),latest_path.c_str(),MOVEFILE_REPLACE_EXISTING|MOVEFILE_WRITE_THROUGH)) {
        latest_error=GetLastError(); return false;
    }
    latest_error=0; return true;
}
std::string profile(const save::ProfileTrace& trace) {
    constexpr const char* names[]{"request", "profile_created", "catalog_created", "first_poll", "prepare", "decode", "transport",
        "catalog_poll", "catalog", "reader", "framing", "checksum", "parse", "overlay", "application", "root", "admission", "write_after_refusal", "output_validation"};
    static_assert(std::size(names) == static_cast<size_t>(save::ProfileStage::count));
    auto out = "{\"request_id\":" + std::to_string(trace.request) + ",\"identity_kind\":\"native_steam_identity\",\"identity_matched\":" +
        (trace.identity_matched ? "true" : "false") + ",\"deadline_basis\":\"native_lifetime\",\"account_network_state\":\"not_observed\",\"downstream_refusals\":" +
        std::to_string(trace.downstream_refusals) + ",\"first_failed_stage\":\"" +
        (trace.failed_stage == save::ProfileStage::count ? "none" : names[static_cast<size_t>(trace.failed_stage)]) +
        "\",\"first_failure\":" + profile_step(trace.failure) + ",\"steps\":{";
    for (size_t i = 0; i < std::size(names); ++i) {
        if (i) out += ',';
        out += "\"" + std::string(names[i]) + "\":" + profile_step(trace.steps[i]);
    }
    const auto& o = trace.ownership;
    const auto yes = [](bool value) { return value ? "true" : "false"; };
    const auto identity = [](const save::ProfileOwner& value) {
        return "{\"profile\":" + std::to_string(value.profile) + ",\"manager\":" + std::to_string(value.manager) +
            ",\"shell\":" + std::to_string(value.shell) + ",\"user_handle\":" + std::to_string(value.user) + "}";
    };
    return out + "},\"ownership\":{\"lifetime\":\"qualified_startup_session\",\"baseline_ready\":" + yes(o.baseline_ready) +
        ",\"session_live\":" + yes(o.session_live) + ",\"stable_owner\":" + yes(o.stable_owner) +
        ",\"same_profile\":" + yes(o.initial.profile == o.latest.profile) + ",\"same_manager\":" + yes(o.initial.manager == o.latest.manager) +
        ",\"same_shell\":" + yes(o.initial.shell == o.latest.shell) + ",\"same_user\":" + yes(o.initial.user == o.latest.user) +
        "},\"ownership_private\":{\"initial\":" + identity(o.initial) + ",\"latest\":" + identity(o.latest) +
        ",\"native_manager\":" + std::to_string(o.native_manager) + ",\"provider_control\":" + std::to_string(o.provider_control) +
        ",\"provider_object\":" + std::to_string(o.provider_object) + ",\"platform_identity\":" + std::to_string(o.platform_identity) + "}}";
}
std::string event(const sc_install_event& e) {
    if (!e.sequence) return "null";
    char expected[65]{}, actual[65]{};
    for (unsigned i=0; i<e.byte_count && i<32; ++i) {
        std::snprintf(expected+i*2,3,"%02x",e.expected_bytes[i]);
        std::snprintf(actual+i*2,3,"%02x",e.actual_bytes[i]);
    }
    return "{\"sequence\":" + std::to_string(e.sequence) + ",\"stage\":" + std::to_string(e.stage) +
        ",\"reason\":" + std::to_string(e.reason) + ",\"at_ms\":" + std::to_string(e.at_ms) +
        ",\"duration_ms\":" + std::to_string(e.duration_ms) + ",\"target_group\":" + std::to_string(e.target_group) +
        ",\"target_index\":" + std::to_string(e.target_index) + ",\"rva\":" + std::to_string(e.rva) +
        ",\"result\":" + std::to_string(e.result) + ",\"win32_error\":" + std::to_string(e.win32_error) +
        ",\"minhook_status\":" + std::to_string(e.minhook_status) + ",\"read_reason\":" + std::to_string(e.read_reason) +
        ",\"expected_bytes\":\"" + expected + "\",\"actual_bytes\":\"" + actual + "\"}";
}
void open(const Snapshot& core, const std::wstring& base) {
    opened = true;
    if (base.empty()) return;
    std::wstring directory = base + L"\\SentinelCore";
    if (!CreateDirectoryW(directory.c_str(),nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    directory += L"\\diagnostics";
    if (!CreateDirectoryW(directory.c_str(),nullptr) && GetLastError() != ERROR_ALREADY_EXISTS) return;
    const auto path = directory + L"\\" + std::to_wstring(core.pid) + L"-" + std::to_wstring(core.process_created) + L".jsonl";
    history_path = path;
    auto telemetry_path = path.substr(0, path.size() - 6) + L".darklord.log";
    auto telemetry_identity = " build_id=" + std::string(core.core.build_id[0] ? core.core.build_id : "unknown") +
        " process_created=" + std::to_string(core.process_created);
    AcquireSRWLockExclusive(&darklord_guard);
    darklord_path.swap(telemetry_path); darklord_identity.swap(telemetry_identity);
    ReleaseSRWLockExclusive(&darklord_guard);
    latest_path=path.substr(0,path.size()-6)+L".latest.json";
    temporary_path=latest_path+L".pending";
    file = CreateFileW(path.c_str(),GENERIC_WRITE,FILE_SHARE_READ,nullptr,CREATE_NEW,FILE_ATTRIBUTE_NORMAL,nullptr);
    if(file==INVALID_HANDLE_VALUE) history_error=GetLastError();
}
}
uint32_t append_telemetry(const char* line, const wchar_t* suffix) noexcept {
    AcquireSRWLockExclusive(&darklord_guard);
    DWORD error = ERROR_PATH_NOT_FOUND;
    try {
        if (!darklord_path.empty()) {
            const std::string record = std::string(line) + darklord_identity + '\n';
            const auto path = darklord_path.substr(0, darklord_path.size() - 13) + suffix;
            WIN32_FILE_ATTRIBUTE_DATA info{};
            if (GetFileAttributesExW(path.c_str(), GetFileExInfoStandard, &info) &&
                (info.nFileSizeHigh || info.nFileSizeLow >= 4 * 1024 * 1024))
                MoveFileExW(path.c_str(), (path + L".previous").c_str(), MOVEFILE_REPLACE_EXISTING);
            const auto output = CreateFileW(path.c_str(), FILE_APPEND_DATA, FILE_SHARE_READ, nullptr,
                OPEN_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
            if (output != INVALID_HANDLE_VALUE) {
                DWORD written = 0;
                error = !WriteFile(output, record.data(), static_cast<DWORD>(record.size()), &written, nullptr) ?
                    GetLastError() : written == record.size() ? ERROR_SUCCESS : ERROR_WRITE_FAULT;
                CloseHandle(output);
            } else error = GetLastError();
        }
    } catch (...) { error = ERROR_NOT_ENOUGH_MEMORY; }
    ReleaseSRWLockExclusive(&darklord_guard);
    return error;
}
uint32_t darklord(const char* line) noexcept { return append_telemetry(line, L".darklord.log"); }
void map_event(MapEvent type, const char* format, ...) noexcept {
    char line[640]{};
    va_list args; va_start(args, format);
    vsnprintf(line, sizeof(line), format, args); va_end(args);
    constexpr size_t limits[]{24, 96, 32};
    const auto index = static_cast<size_t>(type);
    AcquireSRWLockExclusive(&map_guard);
    try {
        auto& records = map_records[index];
        records.push_back({map_sequence + 1, "at_ms=" + std::to_string(GetTickCount64()) + " " + line});
        ++map_sequence;
        if (records.size() > limits[index]) records.pop_front();
    } catch (...) {}
    ReleaseSRWLockExclusive(&map_guard);
}
uint32_t recipe_fault(const char* line) noexcept { return append_telemetry(line, L".recipe.log"); }
uint32_t encounter_recovery(const char* line) noexcept { return append_telemetry(line, L".recovery.log"); }
static void append_history_snapshot(const std::string& line, const std::string& use_json, const special::UseHistory& use_snapshot) {
    auto history_line = line;
    const auto use_at = history_line.find(use_json);
    if (use_at != std::string::npos)
        history_line.replace(use_at, use_json.size(), special_use_history(use_snapshot, exported_use_sequence));
    // two limited generations; file work stays on the diagnostic exporter
    if (file != INVALID_HANDLE_VALUE && history_bytes + history_line.size() > 1024 * 1024) {
        CloseHandle(file); file = INVALID_HANDLE_VALUE;
        if (MoveFileExW(history_path.c_str(), (history_path + L".previous").c_str(), MOVEFILE_REPLACE_EXISTING)) {
            file = CreateFileW(history_path.c_str(), GENERIC_WRITE, FILE_SHARE_READ, nullptr,
                               CREATE_NEW, FILE_ATTRIBUTE_NORMAL, nullptr);
            history_bytes = 0; ++history_rotations;
        }
        if (file == INVALID_HANDLE_VALUE) history_error = GetLastError();
    }
    if(file!=INVALID_HANDLE_VALUE) {
        DWORD written=0;
        if(!WriteFile(file,history_line.data(),static_cast<DWORD>(history_line.size()),&written,nullptr) || written!=history_line.size()) {
            history_error=GetLastError(); CloseHandle(file); file=INVALID_HANDLE_VALUE;
        } else {
            FlushFileBuffers(file); history_bytes+=history_line.size(); ++count;
            const auto preceding = use_snapshot.sequence - use_snapshot.count;
            if (preceding > exported_use_sequence) use_export_lost += preceding - exported_use_sequence;
            exported_use_sequence = use_snapshot.sequence;
        }
    }
}
static bool publish_snapshot(const std::string& line, const std::string& facts, const std::string& use_json,
                             const special::UseHistory& use_snapshot, const std::vector<MapRecord>& records, uint64_t sequence) {
    if(line.size()>131072) throw std::length_error("diagnostic_snapshot_limit");
    const auto previous_count = count;
    append_history_snapshot(with_map_history(line, records, history_map_sequence), use_json, use_snapshot);
    if (count != previous_count) history_map_sequence = sequence;
    if (publish_latest(with_map_history(line, records, 0))) {
        last=facts; latest_map_sequence=sequence;
        return true;
    }
    return false;
}
static std::string tcp_startup(const tcp::Discovery* client) {
    if (client && client->prelaunch && client->check)
        return "\"client_discovery\":{\"check\":" + quoted(client->check) +
               ",\"win32_error\":" + std::to_string(client->error) + "},";
    using State = save::StartupGate::State;
    if (!save::startup_gate.tcp()) return {};
    const char* reason = "failed";
    switch (save::startup_gate.outcome()) {
    case State::pending: reason = "pending"; break;
    case State::ready: reason = "authenticated"; break;
    case State::cancelled: reason = "cancelled"; break;
    case State::mismatch: reason = "control_mismatch"; break;
    case State::replay: reason = "run_replayed"; break;
    case State::missed: reason = "startup_window_missed"; break;
    default: break;
    }
    return "\"tcp_startup\":" + quoted(reason) + ",";
}
static void record_snapshot(const Snapshot& core, uint32_t engine_reason, const tcp::Discovery* client) {
    const auto use_snapshot = special::use_history();
    const auto use_json = special_use_history(use_snapshot);
    const auto install = save::session().installation.inspect();
    const auto session = save::session().inspect();
    const auto campaign = save::session().campaign_run.snapshot();
    const auto flag=[](bool v){return v?"true":"false";};
    const auto campaign_json = std::string("{\"enabled\":")+flag(campaign.enabled)+
        ",\"stage_id\":"+std::to_string(campaign.stage_id)+
        ",\"native_subtype\":"+std::to_string(campaign.native_subtype)+
        ",\"restart_pending\":"+flag(campaign.restart_pending)+
        ",\"restart_status\":"+std::to_string(campaign.restart_status)+
        ",\"restart_sequence\":"+std::to_string(campaign.restart_sequence)+
        ",\"restart_stage_id\":"+std::to_string(campaign.restart_stage_id)+
        ",\"restart_map\":"+quoted(campaign.restart_map.c_str())+
        ",\"restart_reason\":"+quoted(campaign.restart_reason.c_str())+
        ",\"parser_trace\":"+parser_trace(campaign.parser_observation)+
        ",\"resumed\":"+flag(campaign.resumed)+",\"phase\":\""+campaign.phase+"\",\"reason\":\""+campaign.reason+
        "\",\"slot\":\""+campaign.slot+"\",\"map\":\""+campaign.map+"\",\"difficulty\":"+std::to_string(campaign.difficulty)+
        ",\"effective_difficulty\":"+std::to_string(campaign.effective_difficulty)+",\"changes_blocked\":"+std::to_string(campaign.changes_blocked)+
        ",\"source_verified\":"+flag(campaign.source_verified)+",\"parser_completed\":"+flag(campaign.parser_completed)+
        ",\"parser_result\":"+std::to_string(campaign.parser_result)+",\"loaded_difficulty\":"+std::to_string(campaign.loaded_difficulty)+",\"native_saved\":"+flag(campaign.native_saved)+
        ",\"readback_verified\":"+flag(campaign.readback_verified)+",\"continuity_persisted\":"+flag(campaign.continuity_persisted)+
        ",\"native_factory_matched\":"+flag(campaign.native_factory_matched)+
        ",\"operation\":"+std::to_string(campaign.operation)+",\"checkpoint\":"+std::to_string(campaign.checkpoint)+
        ",\"source_checkpoint\":"+std::to_string(campaign.source_checkpoint)+
        ",\"generation_before\":"+std::to_string(campaign.generation_before)+",\"generation_after\":"+std::to_string(campaign.generation_after)+
        ",\"map_active\":"+flag(campaign.map_active)+",\"save_ready\":"+flag(campaign.save_ready)+
        ",\"failure_at_ms\":"+std::to_string(campaign.failure_at_ms)+
        ",\"transition_event\":"+std::to_string(campaign.transition.event_id)+
        ",\"transition_at_ms\":"+std::to_string(campaign.transition.at_ms)+
        ",\"native_return\":"+std::to_string(campaign.transition.native_return)+
        ",\"transition_depth\":"+std::to_string(campaign.transition.depth)+
        ",\"transition_observation_reason\":"+std::to_string(campaign.transition.observation_reason)+
        ",\"transition_observed\":"+flag(campaign.transition.observed)+
        ",\"transition_ended\":"+flag(campaign.transition.ended)+
        ",\"transition_abnormal\":"+flag(campaign.transition.abnormal)+
        ",\"transition_state\":"+std::to_string(campaign.transition.game)+
        ",\"transition_state_read\":"+flag(campaign.transition.state_read)+
        ",\"transition_map_read\":"+flag(campaign.transition.map_read)+
        ",\"transition_difficulty_read\":"+flag(campaign.transition.difficulty_read)+
        ",\"transition_map\":"+quoted(campaign.transition.map.data())+
        ",\"checkpoint_at_ms\":"+std::to_string(campaign.checkpoint_boundary.at_ms)+
        ",\"checkpoint_generation\":"+std::to_string(campaign.checkpoint_boundary.generation_after)+
        ",\"checkpoint_depth\":"+std::to_string(campaign.checkpoint_boundary.depth)+
        ",\"checkpoint_state\":"+std::to_string(campaign.checkpoint_boundary.game)+
        ",\"checkpoint_difficulty\":"+std::to_string(campaign.checkpoint_boundary.difficulty)+
        ",\"checkpoint_state_read\":"+flag(campaign.checkpoint_boundary.state_read)+
        ",\"checkpoint_map_read\":"+flag(campaign.checkpoint_boundary.map_read)+
        ",\"checkpoint_difficulty_read\":"+flag(campaign.checkpoint_boundary.difficulty_read)+"}";
    std::string runtime_history = "[";
    for (const auto& line : commands::diagnostic_history()) {
        if (runtime_history.size() > 1) runtime_history += ',';
        runtime_history += quoted(line.c_str());
    }
    runtime_history += ']';
    const auto common = tcp_startup(client) + "\"runtime_diagnostics\":" + runtime_history + ",\"engine_reason\":" + std::to_string(engine_reason) + ",\"installation\":{\"phase\":" + std::to_string(install.phase) +
        ",\"sequence\":" + std::to_string(install.sequence) + ",\"startup_observation\":" + std::to_string(install.startup_observation) +
        ",\"last_completed_stage\":" + std::to_string(install.last_completed_stage) + ",\"validated\":" + std::to_string(install.validated) +
        ",\"created\":" + std::to_string(install.created) + ",\"enabled\":" + std::to_string(install.enabled) +
        ",\"primary_failure\":" + event(install.primary_failure) + ",\"cleanup_failure\":" + event(install.cleanup_failure) +
        ",\"active\":" + event(install.active) + "},\"admission\":{\"state\":" + std::to_string(session.state) +
        ",\"fault\":" + std::to_string(session.fault) + ",\"flags\":" + std::to_string(session.flags) +
        ",\"prepared_routes\":" + std::to_string(session.prepared_routes) + ",\"required_routes\":" + std::to_string(session.required_routes) +
        ",\"namespace_id\":\"" + session.namespace_id + "\"},\"startup_route\":" + startup_route(save::session().unrouted_trace()) +
        ",\"profile\":" + profile(save::session().profile_trace())+",\"campaign\":"+campaign_json+
        ",\"domain_installed\":{\"inventory\":"+flag(inventory::available())+
        ",\"arsenal\":"+flag(arsenal::available())+",\"runes\":"+flag(runes::available())+
        ",\"weapon_points\":"+flag(weapon_points::available())+",\"special\":"+flag(special::available())+
        ",\"special_selection_route\":"+flag(special::selection_route_available())+
        ",\"deathlink\":"+flag(deathlink::available())+"}"+
        ",\"special_installation\":"+b_trace(special::installation_diagnostics())+
        ",\"arsenal_installation\":"+b_trace(arsenal::installation_diagnostics())+
        ",\"heat_blast_ui\":"+b_trace(arsenal::heat_blast_ui_diagnostics())+
        ",\"special_route\":"+b_trace(special::route_diagnostics())+
        ",\"combat\":"+b_trace(combat::diagnostics())+
        ",\"recipe_first_fault\":"+quoted(expanded::recipe_fault_diagnostic().c_str())+
        ",\"encounter_recovery_history\":"+recovery_history(core)+
        ",\"ammo_refill_history\":"+refill_history(special::refill_history())+
        ",\"controls_directory\":"+quoted(std::filesystem::path(special::input_directory()).u8string().c_str());
    auto runtime = save::session().btrace.snapshot();
    auto input = special::input_diagnostics();
    auto hud = special::hud_diagnostics();
    const auto facts = common + ",\"b_diagnostics\":" + b_trace(runtime) + ",\"special_input\":" + b_trace(input) +
        ",\"special_hud\":" + b_trace(hud) + ",\"special_use_history\":" + use_json;
    uint64_t sequence = 0;
    const auto& records = map_history(sequence);
    if (facts != last || sequence != latest_map_sequence) {
        auto uses = use_snapshot;
        uses.idle_queries = 0;
        const auto change = common + trace_changes(runtime) + trace_changes(input) + trace_changes(hud) +
            special_use_history(uses);
        if (sequence == latest_map_sequence && change == last_change) return;
        const auto& control = client ? client->control_hash : prelaunch::tcp_control().hash;
        const auto line = "{\"schema\":\"sentinel-startup-v1\",\"control_sha256\":\"" + control + "\",\"pid\":" + std::to_string(core.pid) +
            ",\"process_created\":\"" + std::to_string(core.process_created) + "\",\"build_id\":\"" + core.core.build_id +
            "\",\"at_ms\":" + std::to_string(GetTickCount64()) + ",\"diagnostic_storage\":{\"history_records\":"+
            std::to_string(count)+",\"history_bytes\":"+std::to_string(history_bytes)+",\"history_error\":"+
            std::to_string(history_error)+",\"latest_error\":"+std::to_string(latest_error)+
            ",\"history_rotations\":"+std::to_string(history_rotations)+
            ",\"use_export_lost\":"+std::to_string(use_export_lost)+"}," + facts + "}\n";
        if (publish_snapshot(line, facts, use_json, use_snapshot, records, sequence)) {
            last_change = change;
        }
    }
}
void close() noexcept {
    AcquireSRWLockExclusive(&guard);
    if (file != INVALID_HANDLE_VALUE) CloseHandle(file);
    file = INVALID_HANDLE_VALUE;
    opened = false;
    latest_path.clear();
    last.clear();
    last_change.clear();
    ReleaseSRWLockExclusive(&guard);
}
void record(const Snapshot& core, uint32_t engine_reason, const tcp::Discovery* client) noexcept {
    AcquireSRWLockExclusive(&guard);
    try {
        if (!opened && client) open(core, client->base);
        if (!latest_path.empty()) {
            record_snapshot(core, engine_reason, client);
        }
    } catch (...) { /* Diagnostics never change admission or inspection availability. */ }
    ReleaseSRWLockExclusive(&guard);
}
}
