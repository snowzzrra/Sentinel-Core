#include "unlockables.h"
#include "engine/builds/build_descriptor.h"
#include "native_runtime.h"
#include "save_session.h"
#include <algorithm>
#include <cstring>
#include <memory>
#include <string_view>

namespace sentinel::unlockables {
namespace {
constexpr const char* paths[] = {
    "weapon_mastery/shotgun/sticky_bomb",
    "weapon_mastery/shotgun/full_auto",
    "weapon_mastery/heavy_cannon/piercing_bolt",
    "weapon_mastery/heavy_cannon/micro_missiles",
    "weapon_mastery/plasma_rifle/heat_blast",
    "weapon_mastery/plasma_rifle/microwave",
    "weapon_mastery/rocket_launcher/lock_on",
    "weapon_mastery/rocket_launcher/detonate",
    "weapon_mastery/ballista/destroyer",
    "weapon_mastery/ballista/arbalest",
    "weapon_mastery/chaingun/mobile_turret",
    "weapon_mastery/chaingun/energy_shield",
    "weapon_mastery/double_barrel/meat_hook",
    "mission_challenge/e1m3/challenge_2",
    "mission_challenge/e1m3/challenge_3",
    "mission_challenge/e1m4/challenge_3",
    "mission_challenge/e2m1/challenge_2",
    "mission_challenge/e2m1/challenge_3",
    "mission_challenge/e2m2/challenge_2",
    "mission_challenge/e2m2/challenge_3",
    "mission_challenge/e2m3/challenge_1",
    "mission_challenge/e2m3/challenge_2",
    "mission_challenge/e3m1/challenge_2",
    "mission_challenge/e3m1/challenge_3",
    "mission_challenge/e3m2/challenge_1",
    "mission_challenge/e3m2/challenge_2",
    "mission_challenge/e3m2/challenge_3",
    "mission_challenge/e3m2_b/challenge_1",
    "mission_challenge/e3m2_b/challenge_2",
    "mission_challenge/e3m2_b/challenge_3",
    "mission_challenge/e3m3/challenge_2",
    "mission_challenge/e3m3/challenge_3"
};
static_assert(std::size(paths) == SC_UNLOCKABLE_COUNT);

struct Readers {
    uintptr_t registry_slot;
    StatName stat_name;
    Goal goal;
};
Readers readers{};
struct List {
    uintptr_t data;
    int32_t count, capacity;
};
struct Record {
    uintptr_t decl;
    uint8_t completed, enabled, padding[6];
    List rules;
    uint64_t allocation;
};
struct Rule {
    int32_t stat, duration, count;
    uint8_t satisfied, padding[3];
};
static_assert(sizeof(Record) == 0x28 && offsetof(Record, rules) == 0x10 && sizeof(Rule) == 0x10);

template<class T> bool load(uintptr_t base, size_t offset, T& value) {
    engine::LocalMemory memory;
    uintptr_t address = 0;
    return engine::add(base, offset, sizeof(value), address) && !memory.copy(address, &value, sizeof(value)).reason;
}

bool qualify(const engine::Image& image, uintptr_t reference, uint32_t rva, HANDLE stop, uint64_t deadline) {
    engine::LocalMemory memory;
    native::Target target{};
    target.address = image.base + rva;
    if (!load(reference, rva, target.bytes)) return false;
    DWORD64 base = 0;
    if (RtlLookupFunctionEntry(target.address, &base, nullptr))
        return !native::validate_target(memory, image, target, stop, deadline);
    std::array<uint8_t, 256> expected{}, actual{};
    if (!load(reference, rva, expected) || !load(image.base, rva, actual)) return false;
    for (size_t i = 0; i < expected.size(); ++i) {
        if (expected[i] != actual[i]) return false;
        if (expected[i] == 0xc3 && !native::validate_leaf_target(memory, image, target, i + 1, stop, deadline))
            return true;
    }
    return false;
}

bool list_for(uintptr_t player, List& list) {
    uintptr_t manager = 0, owner = 0;
    // 0x1293460 returns the address of the embedded manager
    return engine::add(player, 0x17290 + 0x24a8, 0x11d0, manager) &&
        load(manager, 0x10, owner) && owner == player && load(manager, 0x11c0, list) &&
        list.count > 0 && list.count <= 4096 && list.count <= list.capacity && list.data && !(list.data & 7);
}

bool resolve(uintptr_t registry, uintptr_t decl, const Rule& rule, sc_unlockable_record& row) {
    __try {
        const auto name = readers.stat_name(registry, "gameStat_t", rule.stat, nullptr);
        char text[sizeof(row.rule_0_statname)]{};
        if (!load(reinterpret_cast<uintptr_t>(name), 0, text) || !std::memchr(text, 0, sizeof(text)) ||
            std::strncmp(text, "STAT_", 5) || !text[5]) return false;
        // the save serializer uses the declared goal for a satisfied rule
        const auto count = rule.satisfied ? readers.goal(decl, 0) : rule.count;
        if (count < 0) return false;
        strcpy_s(row.rule_0_statname, text);
        row.rule_0_statCount = count;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool read_rule(uintptr_t registry, const Record& record, sc_unlockable_record& row) {
    const auto& list = record.rules;
    if (record.completed > 1 || record.enabled > 1 || list.count != 1 || list.capacity < 1 || (list.data & 3))
        return false;
    uint32_t flags = 0;
    const bool mission = std::string_view(row.unlockable).find("mission_challenge/") == 0;
    if (!load(record.decl, 0x9c, flags) || ((flags & 2) != 0) != mission) return false;
    Rule rule{};
    if (!load(list.data, 0, rule) || rule.stat < 0 || rule.duration < 0 || rule.satisfied > 1 ||
        !resolve(registry, record.decl, rule, row)) return false;
    row.numUnlockableRules = static_cast<uint32_t>(list.count);
    row.rule_0_statDuration = rule.duration;
    row.rule_0_satisfied = rule.satisfied;
    row.unlockableIsUnlocked = record.completed;
    return true;
}

bool scan(uintptr_t player, uintptr_t registry, sc_unlockables_result& out) {
    List list{}, after{};
    if (!list_for(player, list)) return false;
    bool seen[SC_UNLOCKABLE_COUNT]{};
    for (int32_t i = 0; i < list.count; ++i) {
        Record record{};
        uintptr_t name = 0;
        char text[sizeof(out.records[0].unlockable)]{};
        if (!load(list.data, sizeof(Record) * i, record) || !load(record.decl, 8, name) || !load(name, 0, text))
            return false;
        const std::string_view path(text, strnlen(text, sizeof(text)));
        const auto found = std::find(std::begin(paths), std::end(paths), path);
        if (found == std::end(paths)) continue;
        const auto index = found - std::begin(paths);
        if (seen[index]) return false;
        auto& row = out.records[index];
        row.validity = read_rule(registry, record, row);
        seen[index] = true;
    }
    return list_for(player, after) && list.data == after.data && list.count == after.count &&
        list.capacity == after.capacity;
}

void clear_records(sc_unlockables_result& out) {
    for (size_t i = 0; i < std::size(paths); ++i) {
        out.records[i] = {};
        strcpy_s(out.records[i].unlockable, paths[i]);
    }
}

bool same_evidence(const sc_evidence_scope& a, const sc_evidence_scope& b) {
    return a.readiness == SC_EVIDENCE_READY && b.readiness == SC_EVIDENCE_READY && a.map_name[0] &&
        native::same_scope(a.process, b.process) &&
        !std::memcmp(a.namespace_id, b.namespace_id, sizeof(a.namespace_id)) &&
        !std::memcmp(a.save_binding, b.save_binding, sizeof(a.save_binding)) &&
        !std::memcmp(a.map_name, b.map_name, sizeof(a.map_name));
}
}

void install(const engine::Binding& binding, HANDLE stop) {
    readers = {};
    const auto deadline = native::validation_deadline();
    const auto& image = binding.image;
    if (binding.descriptor != &builds::steam_20260818() ||
        !image.contains(0x47dda20, sizeof(uintptr_t), IMAGE_SCN_MEM_READ, IMAGE_SCN_MEM_EXECUTE)) return;
    std::unique_ptr<void, decltype(&UnmapViewOfFile)> reference(
        engine::map_verified_host(stop, deadline), UnmapViewOfFile);
    if (!reference) return;
    for (const auto rva : {0x1293460u, 0x146f710u, 0x1470f60u, 0x4165b0u, 0xae9190u})
        if (!qualify(image, reinterpret_cast<uintptr_t>(reference.get()), rva, stop, deadline)) return;
    readers = {image.base + 0x47dda20, reinterpret_cast<StatName>(image.base + 0x4165b0),
               reinterpret_cast<Goal>(image.base + 0xae9190)};
}

void observe(uintptr_t player, const sc_evidence_scope& before, sc_unlockables_result& out) {
    out.before_scope = before;
    out.checkpoint_revision = save::session().campaign_run.snapshot().checkpoint;
    out.death_sequence_valid = deathlink::death_sequence(before.namespace_id, out.death_sequence);
    clear_records(out);
    uintptr_t registry = 0;
    if (before.readiness != SC_EVIDENCE_READY || !before.map_name[0]) return;
    if (!readers.stat_name || !readers.goal || !load(readers.registry_slot, 0, registry) || !registry) return;
    if (!scan(player, registry, out)) clear_records(out);
}

void finish(sc_unlockables_result& out, const sc_evidence_scope& after, uint64_t checkpoint) {
    out.after_scope = after;
    if (same_evidence(out.before_scope, after) && checkpoint == out.checkpoint_revision) return;
    out.after_scope.readiness = SC_EVIDENCE_UNPROVEN;
    out.death_sequence_valid = 0;
    out.death_sequence = out.checkpoint_revision = 0;
    clear_records(out);
}

#ifdef SC_NATIVE_TESTING
void use_fixture(const uintptr_t* registry, StatName name, Goal goal) {
    readers = {reinterpret_cast<uintptr_t>(registry), name, goal};
}
#endif
}
