#include "tcp_bridge.h"
#include "engine/builds/build_descriptor.h"
#include "native_test_adapter.h"
#include "native_runtime.h"
#include "inspection_server.h"
#include "sentinel_protocol_generated.h"
#include "win_io.h"
#include "special.h"
#include <intrin.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <thread>
#include <algorithm>
#include <cwchar>
#include <iostream>

#define CHECK(x) do { if (!(x)) { std::fprintf(stderr, "FAIL native host line %d: %s (win32=%lu)\n", __LINE__, #x, GetLastError()); std::exit(1); } } while (0)
using namespace sentinel;
namespace {
std::atomic<uint32_t> owner{0}, game{SC_GAME_IN_GAME}, command{0};
std::atomic<uintptr_t> caller{0}, map{42};
std::atomic<uint64_t> originals{0}, changes{0}, frees{0}, last_return{0};
std::atomic<uint64_t> executions{0};
std::atomic<bool> pause_frames{false}, finish_thread{false}, pending{false}, recurse{false};
std::atomic<unsigned> campaign_map{0};
std::atomic<bool> command_testing{false};
constexpr const char* campaign_maps[]={"fixture/same-name-and-address", "game/sp/e2m2_base/e2m2_base",
    "game/hub/hub", "game/dlc/e4m1_rig/e4m1_rig", "game/dlc2/e5m2_earth/e5m2_earth"};
std::atomic<unsigned> gate_stage{0};
std::atomic<unsigned> observation_case{0};
std::atomic<unsigned> automap_collect_calls{0};
uintptr_t automap_test_object=0;
HANDLE parked = nullptr, wake = nullptr, gate_entered = nullptr, gate_release = nullptr, changed = nullptr;
int root_object = 0, common_object = 0, slot_object = 0;
struct Descriptor { uint8_t checkpoint; bool success; uint32_t destination; };
constexpr uint64_t change_return = UINT64_C(0x1234567800000001);

void fixture_automap_collect(uintptr_t system,uintptr_t key) {
    ++automap_collect_calls;
    if (system==0x1234 && key==0x5678)
        *reinterpret_cast<int32_t*>(automap_test_object+0x134)=3;
}
void fixture_automap_uncollected(uintptr_t object,int state) {
    CHECK(state==1);
    *reinterpret_cast<int32_t*>(object+0x134)=state;
    *reinterpret_cast<uintptr_t*>(object+0x28)=*reinterpret_cast<uintptr_t*>(object+0x18);
}

__declspec(noinline) void fixture_frame(uintptr_t self);
__declspec(noinline) void call_frame() { fixture_frame(reinterpret_cast<uintptr_t>(&common_object)); }
__declspec(noinline) void fixture_frame(uintptr_t self) {
    caller.store(reinterpret_cast<uintptr_t>(_ReturnAddress()));
    originals.fetch_add(GetCurrentThreadId() != 0 && self != 0 ? 1 : 0);
    if (recurse.exchange(false)) call_frame();
}
__declspec(noinline) void fixture_free(uintptr_t root, uintptr_t slot) {
    frees.fetch_add(GetCurrentThreadId() != 0 && root != 0 && slot != 0 ? 1 : 0);
    map.store(0);
}
__declspec(noinline) uint64_t fixture_change(uintptr_t root, uintptr_t descriptor, uintptr_t files) {
    const auto* d = reinterpret_cast<const Descriptor*>(descriptor);
    changes.fetch_add(GetCurrentThreadId() != 0 && files == 0 ? 1 : 0);
    game.store(SC_GAME_LOADING);
    fixture_free(root, reinterpret_cast<uintptr_t>(&slot_object));
    map.store(d->success ? 42 : 0); // intentional exact same address/name fixture
    game.store(d->success ? d->destination : SC_GAME_MAIN_MENU);
    return d->success ? change_return : 0;
}
sc_context_snapshot facts() {
    sc_context_snapshot c{}; c.size = sizeof(c); c.abi_version = SC_CONTEXT_ABI_VERSION;
    c.sampled_at_ms = GetTickCount64();
    c.fields[SC_CONTEXT_GAME_STATE] = {SC_OBSERVATION_OBSERVED, SC_REASON_NONE, game.load(), 0};
    if (game.load() == SC_GAME_IN_GAME && map.load()) {
        c.current_map.validity = SC_OBSERVATION_OBSERVED;
        strcpy_s(c.current_map.bytes, campaign_maps[campaign_map.load()]);
        c.current_map.length = static_cast<uint32_t>(std::strlen(c.current_map.bytes));
    }
    return c;
}
// Real production double-read/budget function on explicit fake memory. These
// fixtures are not native semantic proof and no controls enter production IPC.
    struct ObservationMemory final : engine::Memory {
        unsigned mode, state_reads = 0;
        explicit ObservationMemory(unsigned value) : mode(value) {}
        engine::ReadResult copy(uintptr_t address, void* out, size_t size) override {
            constexpr uintptr_t root = 0x1445ea6f0ULL, object = 0x200000000ULL, data = 0x300000000ULL;
            const char* name = campaign_maps[campaign_map.load()];
            const auto name_size = std::strlen(name)+1;
            const uintptr_t root_table = 0x142aaa730ULL, map_table = 0x142ab30c8ULL;
            uint32_t state[2]{SC_GAME_IN_GAME, 12};
            struct String { uintptr_t table, data; int32_t length; uint32_t allocation; };
            const String text{0x142a67478ULL, data, static_cast<int32_t>(name_size - 1), 4096};
            const void* source = nullptr; size_t width = 0;
            if (address == root) { source = &root_table; width = sizeof(root_table); }
            if (address == root + 0x44) {
                if (mode == 6 && ++state_reads == 2) state[0] = SC_GAME_LOADING;
                source = state; width = sizeof(state);
            }
            if (address == root + 0x50) { source = &object; width = sizeof(object); }
            if (address == object) { source = &map_table; width = sizeof(map_table); }
            if (address == object + 0x9a060) { source = &text; width = sizeof(text); }
            if (address == data) {
                if (mode == 5) return {SC_REASON_PARTIAL_READ, ERROR_PARTIAL_COPY};
                source = name; width = name_size;
            }
            if (!source || size != width) return {SC_REASON_READ_FAILED, ERROR_NOACCESS};
            std::memcpy(out, source, size); return {};
        }
};

sc_context_snapshot observe(context::Evidence& measured) {
    const auto mode = observation_case.load();
    ObservationMemory memory(mode);
    engine::Binding b{}; b.image.base = 0x140000000ULL; b.root = 0x1445ea6f0ULL;
    b.metadata.profile = SC_PROFILE_STEAM_20260818; b.descriptor = &builds::steam_20260818();
    static thread_local int64_t ticks = 0, delta = 0;
    ticks = 0; delta = mode == 3 ? 10000001 : (mode == 4 ? 15000000 : (mode == 9 ? 4600000 : 100000));
    const context::Clock clock{
        [](int64_t& out) { out = ticks; ticks += delta; return true; },
        []() -> uint64_t { return GetTickCount64(); }, 1000000000};
    auto c = context::sample(memory, b, 1, nullptr, context::native_budget_ms, &measured, &clock);
    if (mode == 8) pending.store(true);
    return c;
}
void gate(bool executed) {
    if (executed) ++executions;
    const unsigned expected = executed ? 2u : 1u;
    if (gate_stage.load() != expected) return;
    SetEvent(gate_entered);
    CHECK(WaitForSingleObject(gate_release, 60000) == WAIT_OBJECT_0);
    gate_stage.store(0);
}
template<class Predicate> void until_at(int line, const char* stage, Predicate predicate, uint32_t ms = 30000) {
    const auto deadline = GetTickCount64() + ms;
    while (!predicate()) {
        if (GetTickCount64() >= deadline) {
            const auto n = native::inspect();
            std::fprintf(stderr, "TIMEOUT native host line %d: %s; availability=%u reason=%u hooks=%u "
                "lifecycle=%u generation=%llu context=%llu context_reason=%u gaps=%llu callbacks=%llu "
                "originals=%llu command=%u paused=%u owner=%u callback_thread=%u\n",
                line, stage, n.availability, n.reason, n.installed_hooks, n.lifecycle,
                n.scope.lifecycle_generation, n.context_generation, n.context_reason,
                n.event_gap_count, n.callback_sequence, originals.load(), command.load(),
                pause_frames.load() ? 1u : 0u, owner.load(), n.callback_thread_id);
            std::exit(1);
        }
        Sleep(1);
    }
}
#define until(...) until_at(__LINE__, #__VA_ARGS__, __VA_ARGS__)
void park() { pause_frames.store(true); CHECK(WaitForSingleObject(parked, 60000) == WAIT_OBJECT_0); }
void resume() {
    // consume the parked acknowledgement before a fast next stdin command can mistake it for acknowledgement of a new pause request
    ResetEvent(parked); pause_frames.store(false); SetEvent(wake);
}
void transition(uint32_t action) {
    ResetEvent(changed); command.store(action); resume();
    // inspect() owns the native history lock. Polling it while this fixture
    // drives a lifecycle callback can intentionally produce EVENT_GAP, before
    // the readiness assertion gets a chance to observe the completed event.
    CHECK(WaitForSingleObject(changed, 60000) == WAIT_OBJECT_0);
}
void ready_at(int line) { until_at(line, "ready: published lifecycle context", [] {
    const auto n = native::inspect(); return n.context_generation && !n.context_reason;
}); }
#define ready() ready_at(__LINE__)
struct Child {
    Handle process, output;
    Child(const wchar_t* probe, const std::wstring& args) {
        SECURITY_ATTRIBUTES sa{sizeof(sa), nullptr, TRUE}; Handle writer;
        CHECK(CreatePipe(&output.value, &writer.value, &sa, 32768));
        CHECK(SetHandleInformation(output.value, HANDLE_FLAG_INHERIT, 0));
        STARTUPINFOW si{}; si.cb = sizeof(si); si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdOutput = si.hStdError = writer.value; si.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
        std::wstring line = L"\"" + std::wstring(probe) + L"\" --pid " + std::to_wstring(GetCurrentProcessId()) + L" --json " + args;
        PROCESS_INFORMATION pi{};
        test_tcp::local().inherit_for_probe();
        CHECK(CreateProcessW(nullptr, line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW, nullptr, nullptr, &si, &pi));
        process.value = pi.hProcess; CloseHandle(pi.hThread);
    }
    std::string complete(DWORD expected) {
        CHECK(WaitForSingleObject(process.value, 60000) == WAIT_OBJECT_0);
        DWORD code = 0; CHECK(GetExitCodeProcess(process.value, &code));
        CHECK(code == expected);
        test_tcp::local().reconnect_after_probe();
        std::string text; char bytes[4096]; DWORD count = 0;
        while (ReadFile(output.value, bytes, sizeof(bytes), &count, nullptr) && count) text.append(bytes, count);
        CHECK(text.size() < 32768);
        std::fwrite(text.data(), 1, text.size(), stdout); // kept jsonl in test log
        return text;
    }
};
sc_diagnostic_request request(uint64_t id) {
    sc_diagnostic_request r{}; r.expected = native::inspect().scope;
    r.request_id = id; r.nonce[0] = 17; r.deadline_ms = 5000; return r;
}
generated::submission identity_submission(const char* name) {
    const auto scope = native::inspect().scope;
    generated::submission out{};
    out.reference.scope = {scope.pid, scope.process_created, {}, scope.lifecycle_generation};
    std::copy(std::begin(scope.instance_id), std::end(scope.instance_id), out.reference.scope.instance_id.begin());
    out.reference.namespace_id.fill('0'); out.reference.command_id = name;
    out.reference.command_type = 5; out.reference.payload_revision = 1; out.deadline_ms = 5000;
    return out;
}
void registry_evidence_contract() {
    using registry::EffectEvidence;
    sc_weapon_points_request request{}; request.kind = SC_WUP_GRANT; request.amount = 3;
    sc_weapon_points_result result{}; result.flags = SC_WUP_NATIVE_ENTERED | SC_WUP_BEFORE_VALID | SC_WUP_AFTER_VALID;
    result.balance_after = result.gained_after = 3;
    sc_diagnostic_result execution{}; execution.executed_at_ms = 1;
    const auto* points = registry::handler(registry::Id::weapon_points);
    CHECK(points->classify(request, result, {}).effect == EffectEvidence::no_effect);
    CHECK(points->classify(request, result, execution).effect == EffectEvidence::observed_effect);
    result.balance_after = 2;
    CHECK(points->classify(request, result, execution).effect == EffectEvidence::effect_unknown);
    sc_currency_request battery{}; battery.kind = SC_CURRENCY_GRANT; battery.currency = 4; battery.amount = 2;
    auto observed = currencies::initial(battery);
    observed.flags = SC_CURRENCY_BEFORE_VALID | SC_CURRENCY_AFTER_VALID | SC_CURRENCY_WRITER_ENTERED;
    observed.balance_after = observed.gained_after = 2;
    observed.before_scope.readiness = observed.after_scope.readiness = SC_EVIDENCE_READY;
    const auto* currency = registry::handler(registry::Id::currencies);
    CHECK(currency->classify(battery, observed, execution).effect == EffectEvidence::observed_effect);
    observed.after_scope.readiness = SC_EVIDENCE_UNPROVEN;
    CHECK(currency->classify(battery, observed, execution).effect == EffectEvidence::effect_unknown);
    observed.after_scope.readiness = SC_EVIDENCE_READY; observed.gained_after = 1;
    CHECK(currency->classify(battery, observed, execution).effect == EffectEvidence::effect_unknown);
    sc_deathlink_request remote{}; remote.kind = SC_DEATHLINK_APPLY_REMOTE;
    sc_deathlink_result accepted{}; accepted.outcome = SC_DEATHLINK_OUTCOME_OK;
    const auto* deathlink = registry::handler(registry::Id::deathlink);
    CHECK(deathlink->classify(remote, accepted, execution).effect == EffectEvidence::dispatch_only);
    accepted.outcome = SC_DEATHLINK_OUTCOME_QUEUE_FULL;
    CHECK(deathlink->classify(remote, accepted, execution).effect == EffectEvidence::effect_unknown);
    const auto* descriptor = registry::descriptor(18, 2);
    generated::Payload payload = generated::weapon_points_payload{generated::weapon_points_grant_payload{3}};
    generated::Bytes bytes;
    CHECK(descriptor->encode_payload(payload, bytes));
    CHECK(bytes == generated::Bytes({1,0,0,0,3,0,0,0}));
    generated::Payload decoded{};
    CHECK(descriptor->decode_payload(bytes, decoded));
    CHECK(std::get<generated::weapon_points_grant_payload>(std::get<generated::weapon_points_payload>(decoded)).amount == 3);
}
void identity_registry_contract() {
    using native::Diagnostics;
    registry_evidence_contract();
    for (size_t i = 0; i < generated::descriptor_count; ++i) {
        const auto& descriptor = generated::descriptors[i];
        const auto* handler = registry::handler(static_cast<registry::Id>(descriptor.id));
        CHECK(handler);
        CHECK(handler->admit);
        CHECK(handler->execute);
        CHECK(handler->classify);
    }
    park();
    const auto original = identity_submission("concurrent");
    std::array<Diagnostics::Reply, 8> replies{};
    std::array<std::thread, 8> clients;
    for (size_t i = 0; i < clients.size(); ++i) clients[i] = std::thread([&, i] { replies[i] = native::submit(original, sc_diagnostic_request{}); });
    for (auto& client : clients) client.join();
    for (const auto& reply : replies) { CHECK(reply.execution.state == SC_DIAGNOSTIC_QUEUED); CHECK(reply.reference.fingerprint == replies[0].reference.fingerprint); }
    const auto before = executions.load();
    resume(); until([&] { return native::query(replies[0].reference).execution.state == SC_DIAGNOSTIC_EXECUTED; });
    CHECK(executions.load() == before + 1);
    park();
    auto altered = original; ++altered.save_binding[0];
    CHECK(native::submit(altered, sc_diagnostic_request{}).error == Diagnostics::Error::duplicate_mismatch);
    altered = original; altered.reference.command_type = 18;
    CHECK(native::submit(altered, sc_diagnostic_request{}).error == Diagnostics::Error::duplicate_mismatch);
    CHECK(native::ack(replies[0].reference, replies[0].result_token).retention == Diagnostics::Retention::compact_terminal);
    CHECK(native::submit(original, sc_diagnostic_request{}).execution.state == SC_DIAGNOSTIC_EXECUTED);
    const auto stale = native::submit(identity_submission("stale-context"), sc_diagnostic_request{});
    CHECK(stale.execution.state == SC_DIAGNOSTIC_QUEUED);
    transition(4); ready();
    until([&] { return native::query(stale.reference).execution.state >= SC_DIAGNOSTIC_EXECUTED; });
    const auto blocked = native::query(stale.reference);
    CHECK(blocked.execution.state == SC_DIAGNOSTIC_REJECTED);
    CHECK(!blocked.execution.executed_at_ms);
    CHECK(blocked.reference.scope.generation == original.reference.scope.generation);
    CHECK(native::query(replies[0].reference).execution.state == SC_DIAGNOSTIC_EXECUTED);
    CHECK(native::ack(stale.reference, stale.result_token).error == Diagnostics::Error::none);
    CHECK(executions.load() == before + 1);
    std::puts("PASS native registry concurrent identity, entry context, old-generation query and ack");
}
std::wstring retrieve_args(const sc_diagnostic_request& r, bool cancel) {
    std::array<uint8_t, 16> nonce{}, instance{};
    std::copy(std::begin(r.nonce), std::end(r.nonce), nonce.begin());
    std::copy(std::begin(r.expected.instance_id), std::end(r.expected.instance_id), instance.begin());
    const auto n = instance_text(nonce), i = instance_text(instance);
    return std::wstring(cancel ? L"--diagnostic-cancel" : L"--diagnostic-result") + L" --request-id " +
        std::to_wstring(r.request_id) + L" --nonce " + std::wstring(n.begin(), n.end()) + L" --expect-created " +
        std::to_wstring(r.expected.process_created) + L" --expect-instance " + std::wstring(i.begin(), i.end()) +
        L" --expect-generation " + std::to_wstring(r.expected.lifecycle_generation) +
        L" --deadline-ms " + std::to_wstring(r.deadline_ms);
}
std::atomic<uint32_t> mutations{0}, restriction{7};
std::atomic<bool> mutation_fault{false};
void command_body(uintptr_t, const char* text) {
    CHECK(!std::strcmp(text, "condump AP_SUPPORT_FILE.txt"));
    CHECK(restriction.load() == 0);
    ++mutations;
    if (mutation_fault.load()) RaiseException(EXCEPTION_ACCESS_VIOLATION, 0, 0, nullptr);
}
sc_command_request command_request() {
    sc_command_request value{}; value.execution = request(901);
    std::memcpy(value.namespace_id, SC_COMMAND_PROCESS_NAMESPACE, 65);
    value.kind = SC_COMMAND_CONDUMP; strcpy_s(value.text, "condump AP_SUPPORT_FILE.txt");
    return value;
}
void stopped_result(const sc_command_result& result, bool executed, bool claimed) {
    if (claimed) {
        CHECK(result.execution.cancel_requested);
        CHECK(!result.execution.executed_at_ms);
        CHECK(result.execution.state == SC_DIAGNOSTIC_CANCELLED || result.execution.state == SC_DIAGNOSTIC_REJECTED);
    } else CHECK(result.execution.state == static_cast<uint32_t>(executed ? SC_DIAGNOSTIC_EXECUTED : SC_DIAGNOSTIC_CANCELLED));
    CHECK(mutations.load() == static_cast<unsigned>(executed));
    CHECK(result.outcome == static_cast<uint32_t>(executed ? SC_COMMAND_DISPATCHED : SC_COMMAND_NOT_EXECUTED));
}
void stop_command(const wchar_t* mode, const sc_command_request& value) {
    const bool claimed = !std::wcscmp(mode, L"stop-claimed");
    const bool executed = !std::wcscmp(mode, L"stop-executing");
    if (claimed || executed) {
        ResetEvent(gate_entered); gate_stage.store(executed ? 2 : 1); resume();
        CHECK(WaitForSingleObject(gate_entered, 60000) == WAIT_OBJECT_0);
    }
    CHECK(native::stop());
    if (claimed || executed) {
        CHECK(SetEvent(gate_release));
        until([&] { return native::command_result(value, false).execution.state != SC_DIAGNOSTIC_CLAIMED; });
        park();
    }
    const auto result = native::command_result(value, false);
    stopped_result(result, executed, claimed);
    const auto sequence = native::inspect().callback_sequence, before = originals.load();
    call_frame();
    CHECK(originals.load() == before + 1);
    CHECK(native::inspect().callback_sequence == sequence);
    const auto again = native::command_result(value, false);
    CHECK(again.execution.state == result.execution.state);
    CHECK(again.outcome == result.outcome);
    CHECK(again.native_exception == result.native_exception);
    CHECK(again.execution.executed_at_ms == result.execution.executed_at_ms);
    CHECK(again.execution.completed_at_ms == result.execution.completed_at_ms);
    CHECK(mutations.load() == static_cast<unsigned>(executed));
    CHECK(restriction.load() == 7);
    auto late = command_request(); ++late.execution.request_id;
    CHECK(native::submit_command(late).execution.state == SC_DIAGNOSTIC_REJECTED);
}
void command_scenario(const wchar_t* mode, std::thread& callback) {
    const std::wstring_view name(mode);
    if (name != L"stop-queued" && name != L"stop-claimed" && name != L"stop-executing" &&
        name != L"wrong-command-thread" && name != L"partial-seh") return;
    park();
    command_testing.store(true);
    commands::test_command_calls(command_body, +[] { return restriction.load(); },
        +[](uintptr_t, uint32_t level) { restriction.store(level); }, 1);
    const auto value = command_request();
    CHECK(native::submit_command(value).execution.state == SC_DIAGNOSTIC_QUEUED);
    if (name == L"partial-seh") {
        mutation_fault.store(true); resume();
        until([&] { return native::command_result(value, false).execution.completed_at_ms != 0; });
        park();
        const auto result = native::command_result(value, false);
        CHECK(mutations.load() == 1);
        CHECK(restriction.load() == 7);
        CHECK(result.outcome == SC_COMMAND_NATIVE_FAILED);
        CHECK(result.native_exception == EXCEPTION_ACCESS_VIOLATION);
        CHECK(result.outcome != SC_COMMAND_DISPATCHED);
    } else if (name == L"wrong-command-thread") {
        native::test_post_frame();
        CHECK(native::inspect().reason == SC_NATIVE_WRONG_THREAD);
        CHECK(mutations.load() == 0);
        CHECK(!native::command_result(value, false).execution.executed_at_ms);
    } else stop_command(mode, value);
    CHECK(native::stop());
    finish_thread.store(true); resume(); callback.join();
    CHECK(sc_shutdown() == SC_UNLOAD_RETAINED);
    std::fwprintf(stdout, L"PASS %s\n", mode);
    std::exit(0);
}

}
void protocol_v2_contract(const wchar_t*, void (*)(), void (*)(), HANDLE, HANDLE, std::atomic<unsigned>&, std::atomic<uint64_t>&);
void automap_cases() {
    sc_automap_request automap{}; automap.known=1;
    automap.checked_locations[0]|=uint64_t{1}<<(7770001-SC_AUTOMAP_LOCATION_BASE);
    CHECK(native::test_automap_checked(automap,"game/sp/e1m1_intro/e1m1_intro","ap_automap_location_7770001"));
    CHECK(!native::test_automap_checked(automap,"game/sp/e1m1_intro/e1m1_intro","ap_location_visual_7770001"));
    CHECK(!native::test_automap_checked(automap,"game/sp/e1m2_battle/e1m2_battle","ap_automap_location_7770001"));
    const auto arena_bit = 7773001u - SC_AUTOMAP_LOCATION_BASE;
    automap.checked_locations[arena_bit/64] |= uint64_t{1} << (arena_bit%64);
    CHECK(native::test_automap_checked(automap,"game/sp/e1m1_intro/e1m1_intro","ap_automap_location_7773001"));
    CHECK(!native::test_automap_checked(automap,"game/sp/e1m2_battle/e1m2_battle","ap_automap_location_7773001"));
    for (uint32_t id=7770249;id<=7770252;++id) {
        char name[64]{}; std::snprintf(name,sizeof(name),"ap_automap_location_%u",id);
        const auto bit=id-SC_AUTOMAP_LOCATION_BASE;
        CHECK(!native::test_automap_checked(automap,"game/sp/e2m2_base/e2m2_base",name));
        automap.checked_locations[bit/64]|=uint64_t{1}<<(bit%64);
        CHECK(native::test_automap_checked(automap,"game/sp/e2m2_base/e2m2_base",name));
        CHECK(!native::test_automap_checked(automap,"game/sp/e2m3_core/e2m3_core",name));
        automap.checked_locations[bit/64]&=~(uint64_t{1}<<(bit%64));
        CHECK(!native::test_automap_checked(automap,"game/sp/e2m2_base/e2m2_base",name));
    }
    for (uint32_t id : {7770514u,7770518u}) {
        char name[64]{}; std::snprintf(name,sizeof(name),"ap_automap_location_%u",id);
        const auto bit=id-SC_AUTOMAP_LOCATION_BASE;
        CHECK(!native::test_automap_checked(automap,"game/sp/e1m2_battle/e1m2_battle",name));
        automap.checked_locations[bit/64]|=uint64_t{1}<<(bit%64);
        CHECK(native::test_automap_checked(automap,"game/sp/e1m2_battle/e1m2_battle",name));
        CHECK(!native::test_automap_checked(automap,"game/sp/e1m1_intro/e1m1_intro",name));
    }
    automap.kind=SC_AUTOMAP_PUBLISH;
    std::memset(automap.namespace_id,'a',64);
    automap.execution.expected.pid=71; automap.execution.expected.process_created=101;
    automap.execution.expected.instance_id[0]=1; automap.execution.expected.lifecycle_generation=2;
    automap.execution.request_id=3; automap.execution.nonce[0]=17; automap.execution.deadline_ms=2000;
    std::array<uint8_t,0x150> automap_entry{}; automap_test_object=reinterpret_cast<uintptr_t>(automap_entry.data());
    *reinterpret_cast<int32_t*>(automap_test_object+0x134)=1;
    CHECK(native::test_automap_collect(0x1234,0x5678,automap_test_object,fixture_automap_collect));
    CHECK(*reinterpret_cast<int32_t*>(automap_test_object+0x134)==3);
    CHECK(automap_collect_calls==1);
    CHECK(native::test_automap_collect(0x1234,0x5678,automap_test_object,fixture_automap_collect));
    CHECK(automap_collect_calls==1);
    *reinterpret_cast<int32_t*>(automap_test_object+0x134)=1;
    CHECK(native::test_automap_collect(0x1234,0x5678,automap_test_object,fixture_automap_collect));
    CHECK(*reinterpret_cast<int32_t*>(automap_test_object+0x134)==3);
    CHECK(automap_collect_calls==2);
    *reinterpret_cast<int32_t*>(automap_test_object+0x134)=0;
    *reinterpret_cast<uintptr_t*>(automap_test_object+0x18)=0x12345678;
    CHECK(native::test_automap_uncollected(automap_test_object,fixture_automap_uncollected));
    CHECK(*reinterpret_cast<int32_t*>(automap_test_object+0x134)==1);
    *reinterpret_cast<int32_t*>(automap_test_object+0x134)=0;
    *reinterpret_cast<uintptr_t*>(automap_test_object+0x18)=0;
    CHECK(!native::test_automap_collect(0x1234,0x5678,automap_test_object,fixture_automap_collect));
    CHECK(automap_collect_calls==2);
    *reinterpret_cast<uintptr_t*>(automap_test_object+0x18)=0x12345678;
    CHECK(native::test_automap_collect(0x1234,0x5678,automap_test_object,fixture_automap_collect));
    CHECK(*reinterpret_cast<int32_t*>(automap_test_object+0x134)==3);
    CHECK(automap_collect_calls==3);
}
void first_contact_case() {
    std::array<uint8_t,0xc80> saved_trigger{};
    saved_trigger[0xb9e]=1;
    const auto arm=+[](uintptr_t target,uintptr_t player) {
        CHECK(player==42);
        CHECK(*reinterpret_cast<uint8_t*>(target+0xb9e)==1);
        *reinterpret_cast<uint8_t*>(target+0xb9e)=0;
    };
    const auto trigger=reinterpret_cast<uintptr_t>(saved_trigger.data());
    CHECK(native::test_arm_first_contact(trigger,reinterpret_cast<uintptr_t>(arm),42));
    CHECK(!native::test_arm_first_contact(trigger,reinterpret_cast<uintptr_t>(arm),42));
    saved_trigger[0xb9e]=2;
    CHECK(!native::test_arm_first_contact(trigger,reinterpret_cast<uintptr_t>(arm),42));
    CHECK(!native::test_arm_first_contact(0,reinterpret_cast<uintptr_t>(arm),42));
}
void start_fixture_adapter(HANDLE stop) {
    native::TestAdapter adapter{};
    adapter.root = reinterpret_cast<uintptr_t>(&root_object); adapter.common = reinterpret_cast<uintptr_t>(&common_object);
    adapter.caller = caller.load();
    adapter.owner = [] { return owner.load(); }; adapter.game = [] { return game.load(); };
    adapter.pending = [] { return static_cast<uint8_t>(pending.load()); }; adapter.context = facts; adapter.observe = observe;
    adapter.map = [] { return map.load(); };
    adapter.command_fixture = [] { return command_testing.load(); };
    adapter.checkpoint = [](uintptr_t p, uint8_t& value) { value = reinterpret_cast<const Descriptor*>(p)->checkpoint; return true; };
    adapter.primary = [](uintptr_t p, uintptr_t& value) { value = map.load(); return p == reinterpret_cast<uintptr_t>(&slot_object); };
    adapter.gate = gate;
    const uintptr_t addresses[] = {reinterpret_cast<uintptr_t>(fixture_frame), reinterpret_cast<uintptr_t>(fixture_change), reinterpret_cast<uintptr_t>(fixture_free)};
    engine::LocalMemory memory; engine::Image image;
    CHECK(engine::read_image(memory, reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)), image).reason == SC_REASON_NONE);
    for (unsigned i = 0; i < 3; ++i) {
        adapter.targets[i].address = addresses[i];
        CHECK(memory.copy(addresses[i], adapter.targets[i].bytes.data(), 32).reason == SC_REASON_NONE);
        CHECK(native::validate_target(memory, image, adapter.targets[i], nullptr, GetTickCount64() + 3000) == SC_NATIVE_NONE);
    }
    auto distinct = adapter.targets[0]; distinct.signature_offset = 1;
    CHECK(memory.copy(distinct.address + 1, distinct.signature.data(), 32).reason == SC_REASON_NONE);
    CHECK(native::validate_target(memory, image, distinct, nullptr, GetTickCount64() + 3000) == SC_NATIVE_NONE);
    distinct.signature[0] ^= 1;
    CHECK(native::validate_target(memory, image, distinct, nullptr, GetTickCount64() + 3000) == SC_NATIVE_TARGET_BYTES);
    distinct.signature_offset = UINT32_MAX;
    CHECK(native::validate_target(memory, image, distinct, nullptr, GetTickCount64() + 3000) == SC_NATIVE_TARGET_BOUNDARY);
    // Foreign entry redirection in task-owned code only; parked callback cannot
    // enter it. Validator rejects it without following/overwriting the jump.
    DWORD protect = 0, ignored = 0;
    CHECK(VirtualProtect(reinterpret_cast<void*>(addresses[0]), 32, PAGE_EXECUTE_READWRITE, &protect));
    *reinterpret_cast<uint8_t*>(addresses[0]) = 0xe9;
    CHECK(native::validate_target(memory, image, adapter.targets[0], nullptr, GetTickCount64() + 3000) == SC_NATIVE_TARGET_BYTES);
    std::memcpy(reinterpret_cast<void*>(addresses[0]), adapter.targets[0].bytes.data(), 32);
    CHECK(VirtualProtect(reinterpret_cast<void*>(addresses[0]), 32, protect, &ignored));
    FlushInstructionCache(GetCurrentProcess(), reinterpret_cast<void*>(addresses[0]), 32);
    auto interior = adapter.targets[0]; ++interior.address;
    CHECK(memory.copy(interior.address, interior.bytes.data(), 32).reason == SC_REASON_NONE);
    CHECK(native::validate_target(memory, image, interior, nullptr, GetTickCount64() + 3000) == SC_NATIVE_TARGET_BOUNDARY);
    native::test_start(adapter, current_snapshot(), stop);
    CHECK(native::inspect().availability == SC_NATIVE_ENABLED);
    CHECK(native::inspect().installed_hooks == 7);
    CHECK(native::inspect().lifecycle == SC_LIFETIME_UNOBSERVED);
    CHECK(!native::inspect().context_generation);
}
int currency_service(bool special_service, std::thread& callback) {
        struct Currency { uint32_t current = 0, gained = 0, purchases = 0, other = 41, encounters = 0; } currency;
        weapon_points::Calls calls{
            &currency, [](void*) -> uintptr_t { return 42; },
            [](void* p, uintptr_t, uint32_t& b, uint32_t& g) {
                auto& c = *static_cast<Currency*>(p); b=c.current; g=c.gained; return true;
            },
            [](void* p, uintptr_t, uint32_t amount) -> uint32_t {
                CHECK(GetCurrentThreadId() == owner.load());
                auto& c = *static_cast<Currency*>(p); c.current+=amount; c.gained+=amount; return 0;
            },
            [](void*, uintptr_t) { CHECK(GetCurrentThreadId() == owner.load()); return true; }
        };
        const std::string namespace_id(64,'a');
        weapon_points::use_fixture(calls,namespace_id.c_str());
        special::SnapshotFacts special_facts{};
        if (special_service) {
            special_facts.known = SC_SPECIAL_KNOWN_CRUCIBLE | SC_SPECIAL_KNOWN_HAMMER |
                SC_SPECIAL_KNOWN_SELECTION | SC_SPECIAL_KNOWN_CRUCIBLE_RESOURCE;
            special_facts.native_selected = SC_SPECIAL_WEAPON_CRUCIBLE;
            special_facts.crucible_charge = special_facts.crucible_charge_max = 3;
            special::Calls special_calls{
                &special_facts, [](void*) -> uintptr_t { return 42; },
                [](void* p, uintptr_t, special::SnapshotFacts& out) { out = *static_cast<special::SnapshotFacts*>(p); return true; },
                [](void* p, uintptr_t, uint32_t crucible, uint32_t hammer, uint32_t tier) -> uint32_t {
                    auto& f = *static_cast<special::SnapshotFacts*>(p);
                    f.native_crucible |= static_cast<uint8_t>(crucible);
                    f.native_hammer |= static_cast<uint8_t>(hammer);
                    if (tier >= SC_SPECIAL_HAMMER_TIER_UPGRADED) f.hammer_loot_projected = true;
                    return 0;
                },
                [](void* p, uintptr_t, uint32_t selected) -> uint32_t {
                    static_cast<special::SnapshotFacts*>(p)->native_selected = static_cast<uint8_t>(selected); return 0;
                }, nullptr, nullptr
            };
            special::use_fixture(special_calls,namespace_id.c_str());
        }
        resume(); std::printf("{\"ready\":true,\"pid\":%u}\n",GetCurrentProcessId()); std::fflush(stdout);
        std::string action;
        while (std::cin >> action && action != "quit") {
            park();
            if (action == "encounter") {
                ++currency.encounters;
                if (!weapon_points::suppress(true,weapon_points::direct_source(0xb97fc5),0,1,false)) {
                    ++currency.current; ++currency.gained;
                }
            } else if (action == "purchase") {
                CHECK(currency.current >= 3);
                CHECK(!weapon_points::suppress(true,weapon_points::Source::unknown,0,-3,false));
                currency.current-=3; ++currency.purchases;
            } else if (action == "map") {
                unsigned selected=0; std::cin >> selected; CHECK(selected>=1);
                CHECK(selected<=4);
                campaign_map.store(selected); transition(4); ready(); park();
            } else if (action == "restore") {
                std::cin >> currency.current >> currency.gained >> currency.purchases;
            } else if (action == "namespace") {
                std::string id; std::cin >> id; CHECK(id.size() == 64);
                weapon_points::use_fixture(calls,id.c_str());
            } else CHECK(action == "snapshot");
            std::printf("{\"balance\":%u,\"gained\":%u,\"purchases\":%u,\"other\":%u,\"encounters\":%u}\n",
                currency.current,currency.gained,currency.purchases,currency.other,currency.encounters);
            std::fflush(stdout); resume();
        }
        finish_thread.store(true); resume(); callback.join(); sc_shutdown(); return 0;

}
void basic_lifecycle_cases(const wchar_t* probe) {
        park(); Child stale(probe, L"--diagnostic --deadline-ms 1500");
        until([] { return native::inspect().queued == 1; });
        transition(1);
        CHECK(stale.complete(8).find("scope_mismatch") != std::string::npos); ready();
        CHECK(native::inspect().scope.lifecycle_generation == 2);
        identity_registry_contract();
        Child fresh(probe, L"--diagnostic --deadline-ms 1500");
        CHECK(fresh.complete(0).find("callback_executed") != std::string::npos);
        park(); Child expired(probe, L"--diagnostic --deadline-ms 150");
        CHECK(expired.complete(8).find("\"state\":\"expired\"") != std::string::npos);
        resume(); ready();
        for (unsigned stage = 1; stage <= 2; ++stage) {
            park(); auto r = request(100 + stage);
            auto admitted = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_submit_operation, r);
            CHECK(admitted.result == ProbeResult::ok);
            CHECK(admitted.diagnostic.state == SC_DIAGNOSTIC_QUEUED);
            auto duplicate = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_submit_operation, r);
            CHECK(duplicate.diagnostic.admitted_at_ms == admitted.diagnostic.admitted_at_ms);
            ResetEvent(gate_entered); gate_stage.store(stage); resume();
            CHECK(WaitForSingleObject(gate_entered, 60000) == WAIT_OBJECT_0);
            CHECK(query(GetCurrentProcessId(), 500).result == ProbeResult::ok);
            Child cancel(probe, retrieve_args(r, true));
            const auto cancellation = cancel.complete(8);
            CHECK(cancellation.find("\"state\":\"claimed\"") != std::string::npos);
            CHECK(cancellation.find("\"cancel_requested\":true") != std::string::npos);
            SetEvent(gate_release);
            until([&] { return query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, r).diagnostic.state != SC_DIAGNOSTIC_CLAIMED; });
            auto completed = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, r);
            CHECK(completed.result == ProbeResult::ok);
            CHECK(completed.diagnostic.cancel_requested);
            CHECK(completed.diagnostic.state == static_cast<uint32_t>(stage == 1 ? SC_DIAGNOSTIC_CANCELLED : SC_DIAGNOSTIC_EXECUTED));
        }
        ready(); park(); pending.store(true);
        auto r = request(200); CHECK(query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_submit_operation, r).diagnostic.state == SC_DIAGNOSTIC_QUEUED);
        resume(); until([&] { return query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, r).diagnostic.state >= SC_DIAGNOSTIC_EXECUTED; });
        CHECK(query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, r).diagnostic.reason == SC_NATIVE_TRANSITION); pending.store(false);
        park(); transition(2); until([] { return native::inspect().lifecycle == SC_LIFETIME_FAILED; });
        CHECK(!native::inspect().context_generation);
        CHECK(last_return.load() == 0);
        park(); transition(3); until([] { return native::inspect().lifecycle == SC_LIFETIME_MENU; });
        CHECK(!native::inspect().context_generation);
        park(); transition(1); ready();
        recurse.store(true); until([] { return native::inspect().reason == SC_NATIVE_REENTRANT; });

}
void observation_budget_case(const wchar_t* probe, unsigned mode) {
            park(); observation_case.store(mode);
            const auto req = request(300 + mode);
            const auto admitted = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_submit_operation, req);
            CHECK(admitted.diagnostic.state == SC_DIAGNOSTIC_QUEUED);
            resume(); until([&] { return query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, req).diagnostic.state >= SC_DIAGNOSTIC_EXECUTED; });
            const auto out = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, req);
            CHECK(out.result == ProbeResult::ok);
            CHECK(out.detail.revision == 1);
            CHECK(out.detail.observation_attempted);
            CHECK(out.detail.timing_valid);
            CHECK(out.detail.observation_budget_ns == 10000000);
            CHECK(out.detail.observation_elapsed_ns == (mode == 3 ? 10000001u : (mode == 4 ? 15000000u : (mode == 9 ? 4600000u : 100000u))));
            if (mode == 1 || mode == 9) { CHECK(out.diagnostic.state == SC_DIAGNOSTIC_EXECUTED); CHECK(out.detail.observation_accepted); }
            else {
                CHECK(out.diagnostic.state == SC_DIAGNOSTIC_REJECTED);
                CHECK(!out.diagnostic.current_map.length);
                CHECK(!out.diagnostic.observed_at_ms);
                if (mode == 3 || mode == 4) { CHECK(out.diagnostic.reason == SC_NATIVE_BUDGET); CHECK(out.detail.stage == SC_STAGE_OBSERVATION_BUDGET); }
                if (mode == 5) { CHECK(out.detail.map_reason == SC_REASON_PARTIAL_READ); CHECK(out.detail.map_error == ERROR_PARTIAL_COPY); }
                if (mode == 6) { CHECK(out.detail.state_reason == SC_REASON_TRANSITION); CHECK(out.detail.stage == SC_STAGE_FRESH_CONTEXT); }
                if (mode == 8) { CHECK(out.detail.stage == SC_STAGE_PENDING_AFTER); CHECK(out.detail.pending_before == 1); CHECK(out.detail.pending_after == 2); }
            }
            Child captured(probe, retrieve_args(req, false));
            CHECK(captured.complete(mode == 1 || mode == 9 ? 0 : 8).find("\"observation_attempted\":true") != std::string::npos);
            const auto again = query_diagnostic(GetCurrentProcessId(), 2000, diagnostic_detail_result_operation, req);
            CHECK(std::memcmp(&out.detail, &again.detail, sizeof(out.detail)) == 0);
            observation_case.store(0); pending.store(false); ready();

}
void wrong_thread_cases(const wchar_t* probe) {
        for (const unsigned mode : {1u, 3u, 9u, 4u, 5u, 6u, 8u}) {
            observation_budget_case(probe, mode);
    }
        park(); owner.store(0); resume(); until([] { return native::inspect().reason == SC_NATIVE_WRONG_THREAD; });

}
void installation_inspection_cases(const wchar_t* probe) {
    sc_native_snapshot exact{};
    sc_save_admission_snapshot admission_status{};
    CHECK(sc_save_admission_inspect(SC_SAVE_ADMISSION_ABI_VERSION, sizeof(admission_status), &admission_status) == SC_OK);
    CHECK(admission_status.size == 160);
    CHECK(admission_status.state == SC_SAVE_SESSION_PREPARED);
    const auto installation_query = query_save_installation(GetCurrentProcessId(), 1000);
    CHECK(installation_query.result == ProbeResult::ok);
    CHECK(installation_query.installation.attempt == 1);
    Child installation_probe(probe, L"--save-installation");
    const auto installation_json = installation_probe.complete(0);
    CHECK(installation_json.find("\"operation\":\"save_installation\"") != std::string::npos);
    CHECK(installation_json.find("\"primary_failure\":{") != std::string::npos);
    CHECK(installation_json.find("GetTickCount64") != std::string::npos);
    CHECK(installation_query.installation.primary_failure.sequence);
    sc_save_installation_snapshot installation_status{};
    CHECK(sc_save_installation_inspect(1, sizeof(installation_status), &installation_status) == SC_OK);
    CHECK(installation_status.primary_failure.sequence == installation_query.installation.primary_failure.sequence);
    CHECK(sc_save_installation_inspect(2, sizeof(installation_status), &installation_status) == SC_ABI_MISMATCH);
    CHECK(sc_save_installation_inspect(1, sizeof(installation_status)-1, &installation_status) == SC_INVALID_ARGUMENT);
    CHECK(sc_save_admission_inspect(SC_SAVE_ADMISSION_ABI_VERSION + 1, sizeof(admission_status), &admission_status) == SC_ABI_MISMATCH);
    CHECK(sc_save_admission_inspect(SC_SAVE_ADMISSION_ABI_VERSION, sizeof(admission_status) - 1, &admission_status) == SC_INVALID_ARGUMENT);
    CHECK(sc_save_admission_inspect(SC_SAVE_ADMISSION_ABI_VERSION, sizeof(admission_status), nullptr) == SC_INVALID_ARGUMENT);
    CHECK(sc_native_inspect(SC_NATIVE_ABI_VERSION, sizeof(exact), &exact) == SC_OK);
    CHECK(sc_native_inspect(SC_NATIVE_ABI_VERSION + 1, sizeof(exact), &exact) == SC_ABI_MISMATCH);
    CHECK(sc_native_inspect(SC_NATIVE_ABI_VERSION, sizeof(exact) - 1, &exact) == SC_INVALID_ARGUMENT);
}
void fixture_frames() {
        owner.store(GetCurrentThreadId());
        while (!finish_thread.load()) {
            if (pause_frames.load()) {
                SetEvent(parked); WaitForSingleObject(wake, 5000); ResetEvent(parked); continue;
            }
            const auto action = command.exchange(0);
            if (action) {
                Descriptor descriptor{static_cast<uint8_t>(action == 1 ? 2 : 0), action != 2,
                                      static_cast<uint32_t>(action == 3 ? SC_GAME_MAIN_MENU : SC_GAME_IN_GAME)};
                last_return.store(fixture_change(reinterpret_cast<uintptr_t>(&root_object), reinterpret_cast<uintptr_t>(&descriptor), 0));
                SetEvent(changed);
            }
            call_frame(); Sleep(2); // only this task-owned host synthesizes frames
        }

}
int isolated_host(wchar_t** argv) {
    test_tcp::Program copy(argv[0], 0);
    const auto probe = std::filesystem::absolute(argv[1]).wstring();
    auto line = L"\"" + copy.exe.wstring() + L"\" \"" + probe + L"\" \"" + argv[2] + L"\" --isolated";
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION pi{};
    CHECK(CreateProcessW(copy.exe.c_str(), line.data(), nullptr, nullptr, TRUE, 0, nullptr,
                         copy.root.c_str(), &startup, &pi));
    Handle process(pi.hProcess), thread(pi.hThread);
    CHECK(WaitForSingleObject(process.value, INFINITE) == WAIT_OBJECT_0);
    DWORD result = 1;
    CHECK(GetExitCodeProcess(process.value, &result));
    return static_cast<int>(result);
}
int wmain(int argc, wchar_t** argv) {
    if (argc == 3) return isolated_host(argv);
    CHECK(argc == 4 && std::wcscmp(argv[3], L"--isolated") == 0);
    const wchar_t* probe = argv[1];
    automap_cases();
    parked = CreateEventW(nullptr, TRUE, FALSE, nullptr); wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    gate_entered = CreateEventW(nullptr, TRUE, FALSE, nullptr); gate_release = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    changed = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    CHECK(parked);
    CHECK(wake);
    CHECK(gate_entered);
    CHECK(gate_release);
    CHECK(changed);
    Handle stop(CreateEventW(nullptr, TRUE, FALSE, nullptr)); CHECK(stop);
    auto& bridge = test_tcp::local();
    CHECK(sc_initialize(SC_ABI_VERSION, SC_CAP_INSPECTION | SC_CAP_LIFECYCLE) == SC_OK);
    bridge.attach(GetCurrentProcess());
    until([] { return native::inspect().availability == SC_NATIVE_DISABLED; });
    CHECK(native::inspect().reason == SC_NATIVE_UNKNOWN_BUILD);
    CHECK(!native::inspect().installed_hooks);
    auto old = query_context(GetCurrentProcessId(), 2000); CHECK(old.result == ProbeResult::ok);
    CHECK(old.context.profile == SC_PROFILE_NONE);
    Child unknown(probe, L"--native"); CHECK(unknown.complete(0).find("unknown_build") != std::string::npos);
    std::thread callback(fixture_frames);
    until([] { return caller.load() && originals.load(); }); park();
    first_contact_case();
    start_fixture_adapter(stop.value);
    transition(1); ready();
    command_scenario(argv[2], callback);
    protocol_v2_contract(argv[2], park, resume, gate_entered, gate_release, gate_stage, executions);
    const bool special_service = std::wcscmp(argv[2], L"special-service") == 0;
    if (std::wcscmp(argv[2], L"weapon-points-service") == 0 || special_service) {
        return currency_service(special_service, callback);
    }
    CHECK(last_return.load() == change_return);
    CHECK(changes.load() == 1);
    CHECK(frees.load() == 1);
    CHECK(native::inspect().scope.lifecycle_generation == 1);
    CHECK(native::inspect().checkpoint_flag);
    Child normal(probe, L"--diagnostic --deadline-ms 1500");
    const auto successful = normal.complete(0);
    CHECK(successful.find("callback_executed") != std::string::npos);
    CHECK(native::inspect().callback_thread_id == owner.load());
    CHECK(owner.load() != GetCurrentThreadId());
    if (std::wcscmp(argv[2], L"basic") == 0) {
        basic_lifecycle_cases(probe);
    } else if (std::wcscmp(argv[2], L"wrong-thread") == 0) {
        wrong_thread_cases(probe);
    } else {
        park();
        const auto generation = native::inspect().scope.lifecycle_generation;
        if (std::wcscmp(argv[2], L"unobserved-map") == 0) map.store(43);
        else game.store(SC_GAME_LOADING);
        resume(); until([] { return native::inspect().reason == SC_NATIVE_EVENT_GAP; });
        CHECK(native::inspect().scope.lifecycle_generation == generation); // observation can't mint a generation
    }
    CHECK(!native::inspect().context_generation);
    CHECK(native::inspect().event_gap_count);
    const auto original_count = originals.load();
    installation_inspection_cases(probe);
    const auto identity = current_snapshot();
    inspection_failed(ERROR_GEN_FAILURE);
    CHECK(sc_initialize(SC_ABI_VERSION, 0) == SC_UNLOAD_RETAINED);
    CHECK(current_snapshot().instance == identity.instance); // a kept service failure can't rebind live hooks
    CHECK(sc_shutdown() == SC_UNLOAD_RETAINED);
    CHECK(sc_shutdown() == SC_UNLOAD_RETAINED);
    CHECK(native::retained());
    CHECK(sc_initialize(SC_ABI_VERSION, 0) == SC_UNLOAD_RETAINED);
    CHECK(native::inspect().availability == SC_NATIVE_RETAINED);
    call_frame(); CHECK(originals.load() > original_count);
    bridge.detach();
    CHECK(query(GetCurrentProcessId(), 500).result == ProbeResult::endpoint_absent);
    finish_thread.store(true); resume(); callback.join();
    CloseHandle(parked); CloseHandle(wake); CloseHandle(gate_entered); CloseHandle(gate_release); CloseHandle(changed);
    std::puts("PASS actual MinHook attach/original/trampoline, task-owned callback thread, separate probe/IPC, stale scope and cancellation states, retained shutdown; HARNESS ONLY, NOT DOOM SEMANTICS");
}
