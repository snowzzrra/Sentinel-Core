#include "engine/builds/build_descriptor.h"
#include "context_observer.h"
#include <cstring>
#include <cmath>

namespace sentinel::context {
namespace {
sc_context_field unknown(uint32_t reason, uint32_t error = 0) {
    return {SC_OBSERVATION_UNKNOWN, reason, 0, error};
}
sc_context_field observed(uint64_t value) { return {SC_OBSERVATION_OBSERVED, SC_REASON_NONE, value, 0}; }
void invalidate_map(sc_context_map& map, uint32_t reason, uint32_t error = 0) {
    map = {}; map.reason = reason; map.win32_error = error;
}
template<class T> engine::ReadResult read(engine::Memory& memory, uintptr_t owner, size_t offset, T& value) {
    value = {};
    uintptr_t address = 0;
    if (!engine::add(owner, offset, sizeof(value), address)) return {SC_REASON_OUT_OF_RANGE, 0};
    const auto result = memory.copy(address, &value, sizeof(value));
    if (result.reason) value = {};
    return result;
}
struct State { uint32_t value = 0, changed_ms = 0; };
struct String { uintptr_t vtable = 0, data = 0; int32_t length = 0; uint32_t allocation = 0; };
static_assert(sizeof(State) == 8 && sizeof(String) == 24, "Native x64 layout");
struct Frame {
    uintptr_t root_vtable = 0, map = 0, map_vtable = 0;
    State state{};
    String string{};
    engine::ReadResult state_result{}, map_result{};
    sc_context_map name{};
};
engine::ReadResult read_map_name(engine::Memory& memory, Frame& f, engine::ReadResult status) {
    // idStr stores inline and heap capacity in bits 0..29
    const auto capacity = f.string.allocation & 0x3fffffff;
    if (f.string.length < 0 || static_cast<uint32_t>(f.string.length) >= capacity) {
        status.reason = SC_REASON_INVALID_VALUE;
        return status;
    }
    if (!f.string.length) {
        status.reason = SC_CONTEXT_EMPTY_NAME;
        return status;
    }
    if (static_cast<uint32_t>(f.string.length) >= SC_CONTEXT_MAP_CAPACITY) {
        status.reason = SC_CONTEXT_NAME_TOO_LONG;
        return status;
    }
    uintptr_t address = 0;
    const auto width = static_cast<size_t>(f.string.length) + 1;
    if (!engine::add(f.string.data, 0, width, address))
        status.reason = SC_REASON_OUT_OF_RANGE;
    else
        status = memory.copy(address, f.name.bytes, width);
    if (status.reason) return status;
    if (f.name.bytes[f.string.length] != 0) status.reason = SC_REASON_INVALID_VALUE;
    for (int32_t i = 0; i < f.string.length; ++i)
        if (static_cast<unsigned char>(f.name.bytes[i]) < 32 ||
            static_cast<unsigned char>(f.name.bytes[i]) > 126)
            status.reason = SC_REASON_INVALID_VALUE;
    if (!status.reason) {
        f.name.validity = SC_OBSERVATION_OBSERVED;
        f.name.length = static_cast<uint32_t>(f.string.length);
    }
    return status;
}

engine::ReadResult read_map_frame(engine::Memory& memory, const engine::Binding& b, Frame& f) {
    const auto& descriptor = *b.descriptor;
    auto status = read(memory, b.root, descriptor.map_offset, f.map);
    if (!status.reason && !f.map) status.reason = SC_REASON_PARENT_NULL;
    if (!status.reason && f.map % 8) status.reason = SC_REASON_INVALID_VALUE;
    if (!status.reason) status = read(memory, f.map, 0, f.map_vtable);
    if (!status.reason && f.map_vtable != b.image.base + descriptor.map_vtable)
        status.reason = SC_REASON_INVALID_VALUE;
    if (!status.reason) status = read(memory, f.map, descriptor.name_offset, f.string);
    if (!status.reason) status = read_map_name(memory, f, status);
    return status;
}

Frame frame(engine::Memory& memory, const engine::Binding& b) {
    Frame f;
    const auto& descriptor = *b.descriptor;
    auto status = read(memory, b.root, 0, f.root_vtable);
    if (!status.reason && f.root_vtable != b.image.base + descriptor.root_vtable)
        status.reason = SC_REASON_INVALID_VALUE;
    if (status.reason) { f.state_result = f.map_result = status; return f; }
    f.state_result = read(memory, b.root, descriptor.state_offset, f.state);
    if (!f.state_result.reason && f.state.value > SC_GAME_IN_GAME)
        f.state_result.reason = SC_REASON_INVALID_VALUE;
    if (f.state_result.reason) { f.map_result = f.state_result; return f; }
    if (f.state.value != SC_GAME_IN_GAME) {
        f.map_result.reason = f.state.value == SC_GAME_LOADING ? SC_REASON_TRANSITION : SC_CONTEXT_MENU_WORLD;
        return f;
    }
    status = read_map_frame(memory, b, f);
    f.map_result = status;
    return f;
}
bool same_state(const Frame& a, const Frame& b) {
    return a.root_vtable == b.root_vtable && a.state.value == b.state.value && a.state.changed_ms == b.state.changed_ms;
}
bool same_map(const Frame& a, const Frame& b) {
    return same_state(a, b) && a.map == b.map && a.map_vtable == b.map_vtable &&
        a.string.vtable == b.string.vtable && a.string.data == b.string.data &&
        a.string.length == b.string.length && a.string.allocation == b.string.allocation &&
        a.name.length == b.name.length && std::memcmp(a.name.bytes, b.name.bytes, sizeof(a.name.bytes)) == 0;
}
}
sc_context_snapshot unavailable(uint32_t reason) {
    sc_context_snapshot s{}; s.size = sizeof(s); s.abi_version = SC_CONTEXT_ABI_VERSION;
    s.sample_reason = s.root_locator_reason = s.disk_hash_reason = reason;
    invalidate_map(s.current_map, reason);
    for (auto& field : s.fields) field = unknown(reason);
    return s;
}
const Clock& observation_clock() {
    static const Clock clock{
        [](int64_t& value) { LARGE_INTEGER q{}; const bool ok = QueryPerformanceCounter(&q) != FALSE; value = q.QuadPart; return ok; },
        []() -> uint64_t { return GetTickCount64(); },
        []() -> int64_t { LARGE_INTEGER f{}; return QueryPerformanceFrequency(&f) ? f.QuadPart : 0; }()};
    return clock;
}
static void enforce_context_budget(const Clock& clock, bool started, int64_t begin, uint32_t budget_ms,
                                   Evidence& measured, engine::ReadResult& state_error,
                                   engine::ReadResult& map_error) {
    int64_t end = 0;
    measured.timing_valid = started && clock.counter(end) && end >= begin;
    measured.state = state_error;
    measured.map = map_error;
    if (!measured.timing_valid) {
        measured.timing_error = ERROR_INVALID_DATA;
        state_error = map_error = {SC_REASON_INTERNAL_ERROR, measured.timing_error};
    } else {
        const double ticks = static_cast<double>(end - begin);
        measured.elapsed_ns =
            static_cast<uint64_t>(std::ceil(ticks * 1000000000.0 / static_cast<double>(clock.frequency)));
        // use the counter clock for the 2 ms check; don't use rounded uptime, round down an overrun or skip
        // descheduled time
        if (ticks > static_cast<double>(clock.frequency) * budget_ms / 1000.0)
            state_error = map_error = {SC_REASON_BUDGET, 0};
    }
}

static void publish_context_fields(sc_context_snapshot& s, const Frame& second,
                                   engine::ReadResult state_error, engine::ReadResult map_error) {
    s.fields[SC_CONTEXT_GAME_STATE] =
        state_error.reason ? unknown(state_error.reason, state_error.error) : observed(second.state.value);
    s.fields[SC_CONTEXT_STATE_CHANGED_MS] = state_error.reason
                                                ? unknown(state_error.reason, state_error.error)
                                                : observed(second.state.changed_ms);
    if (map_error.reason)
        invalidate_map(s.current_map, map_error.reason, map_error.error);
    else
        s.current_map = second.name;
    s.sample_reason = state_error.reason ? state_error.reason : map_error.reason;
}

static void verify_frame_state(engine::Memory& memory, const engine::Binding& b, const Frame& first,
                               engine::ReadResult& state_error, engine::ReadResult& map_error) {
    if (state_error.reason) return;
    State current{};
    state_error = read(memory, b.root, b.descriptor->state_offset, current);
    if (!state_error.reason && (current.value != first.state.value || current.changed_ms != first.state.changed_ms))
        state_error.reason = SC_REASON_TRANSITION;
    if (state_error.reason) map_error = state_error;
}

static void observe_context(engine::Memory& memory, const engine::Binding& b, sc_context_snapshot& s,
                            HANDLE stop, uint32_t budget_ms, Evidence& measured, const Clock& clock, uintptr_t bound_frame_map) {
    int64_t begin = 0;
    const bool started = clock.frequency > 0 && clock.counter(begin);
    const auto first = frame(memory, b);
    auto state_error = first.state_result, map_error = first.map_result;
    if (bound_frame_map) {
        verify_frame_state(memory, b, first, state_error, map_error);
        measured.bound_map_changed = !map_error.reason && first.map != bound_frame_map;
        if (measured.bound_map_changed) map_error.reason = SC_REASON_TRANSITION;
    } else {
        const auto second = frame(memory, b);
        if (!state_error.reason) state_error = second.state_result;
        if (!map_error.reason) map_error = second.map_result;
        if (!state_error.reason && !same_state(first, second)) state_error.reason = SC_REASON_TRANSITION;
        if (!map_error.reason && !same_map(first, second)) map_error.reason = SC_REASON_TRANSITION;
    }
    enforce_context_budget(clock, started, begin, budget_ms, measured, state_error, map_error);
    if (stop && WaitForSingleObject(stop, 0) != WAIT_TIMEOUT)
        state_error.reason = map_error.reason = SC_REASON_CANCELLED;
    publish_context_fields(s, first, state_error, map_error);
}

sc_context_snapshot sample(engine::Memory& memory, const engine::Binding& b, uint64_t sequence, HANDLE stop,
                           uint32_t budget_ms, Evidence* evidence, const Clock* supplied_clock, uintptr_t bound_frame_map) {
    const auto& clock = supplied_clock ? *supplied_clock : observation_clock();
    Evidence measured{};
    const auto start = clock.uptime(); measured.started_at_ms = start;
    measured.budget_ns = uint64_t(budget_ms) * 1000000;
    auto s = unavailable(SC_REASON_NOT_SAMPLED);
    s.sequence = sequence; s.profile = b.metadata.profile; s.locator_revision = b.metadata.locator_revision;
    s.root_locator_reason = b.metadata.root_locator_reason; s.disk_hash_reason = b.metadata.disk_hash_reason;
    std::memcpy(s.disk_sha256, b.metadata.disk_sha256, sizeof(s.disk_sha256));
    for (size_t i = SC_CONTEXT_LOAD_SERIAL; i < SC_CONTEXT_FIELD_COUNT; ++i) s.fields[i] = unknown(SC_CONTEXT_UNSUPPORTED);
    uint32_t reason = b.metadata.pe_reason;
    if (!reason && s.profile != SC_PROFILE_STEAM_20260818) reason = SC_REASON_PROFILE_UNRECOGNIZED;
    if (!reason && !b.root) reason = s.root_locator_reason ? s.root_locator_reason : SC_REASON_PARENT_UNAVAILABLE;
    if (!reason) s.layout_revision = 1;
    if (stop && WaitForSingleObject(stop, 0) != WAIT_TIMEOUT) reason = SC_REASON_CANCELLED;
    if (!reason) {
        observe_context(memory, b, s, stop, budget_ms, measured, clock, bound_frame_map);
    } else {
        measured.state = measured.map = {reason, 0};
        invalidate_map(s.current_map, reason);
        s.fields[SC_CONTEXT_GAME_STATE] = s.fields[SC_CONTEXT_STATE_CHANGED_MS] = unknown(reason);
        s.sample_reason = reason;
    }
    s.sampled_at_ms = clock.uptime(); s.duration_ms = static_cast<uint32_t>(s.sampled_at_ms - start);
    if (evidence) *evidence = measured;
    return s;
}
sc_context_snapshot freshness(sc_context_snapshot s, uint64_t now) {
    if (s.sampled_at_ms && (now < s.sampled_at_ms || now - s.sampled_at_ms > 1000)) {
        s.sample_reason = SC_REASON_STALE; invalidate_map(s.current_map, SC_REASON_STALE);
        for (auto& field : s.fields) if (field.reason != SC_CONTEXT_UNSUPPORTED) field = unknown(SC_REASON_STALE);
    }
    return s;
}
}
