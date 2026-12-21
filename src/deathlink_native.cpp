#include "engine/builds/build_descriptor.h"
#include "deathlink.h"
#include "native_target.h"
#include "save_session.h"
#include "save_campaign_native.h"
#include "campaign_menu.h"
#include "MinHook.h"
#include "engine/hooks/hook_set.h"
#include <atomic>
#include <cstring>
#include <algorithm>

namespace sentinel::deathlink {
namespace {
hooks::HookSet hook_set("deathlink");

std::atomic<bool> ready{false};
uintptr_t image_base = 0, engine_root = 0;
uint32_t image_size = 0;

// checked against steam image 9809708c; all addresses are offsets from the image base
constexpr uint32_t rva_player = 0x69af70;             // get the player at this index
constexpr uint32_t rva_damage_typeinfo = 0x1631e80;   // get the damage declaration type
constexpr uint32_t rva_find_decl = 0x17aa5d0;         // look up the declaration with this type, path and flags
constexpr uint32_t rva_protection = 0x1424150;        // native death-prevention/invulnerability state
constexpr uint32_t rva_damage_immunity = 0x163ffe0;   // damage checks timed immunity
constexpr uint32_t rva_player_death = 0x11feae0;      // record a real local player death
constexpr uint32_t rva_player_killed = 0x13eddd0;     // native terminal death transition
constexpr uint32_t rva_player_is_dead = 0x13eccd0;    // check if the player is dead
constexpr uint32_t rva_extra_life = 0xa9c230;         // try using an extra life
constexpr uint32_t rva_player_damage_slot = 0x4e8;    // player vtable slot for native damage

// player/default exempts this damage from brink of death
const char* const LETHAL_DAMAGE_PATH = "damage/ai/zombie/flame";
constexpr float lethal_damage_scale = 2000.0f;

using PlayerAt = uintptr_t(*)(uintptr_t, uint32_t);
using DamageTypeInfo = uintptr_t(*)();
using FindDecl = uintptr_t(*)(uintptr_t, const char*, int);
using Protection = char(*)(uintptr_t);
using PlayerDeath = void(*)(uintptr_t);
using TryExtraLife = char(*)(uintptr_t, uintptr_t);
using DamageCall = void(*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t, float, uintptr_t, uintptr_t);
using PlayerHealth = float(*)(uintptr_t);

PlayerDeath original_player_death = nullptr;
TryExtraLife original_extra_life = nullptr;
using ReloadCheckpoint=void(*)();
ReloadCheckpoint original_reload_checkpoint=nullptr;

std::atomic<bool> application_active{false};
std::atomic<uint32_t> application_deaths{0};
std::atomic<uint32_t> application_extra_lives{0};

#ifdef SC_NATIVE_TESTING
char fixture_namespace[65]{};
#endif

uintptr_t player(void*) {
    __try {
        const auto map = *reinterpret_cast<uintptr_t*>(engine_root + 0x50);
        return map ? reinterpret_cast<PlayerAt>(image_base + rva_player)(map, 0) : 0;
    } __except(EXCEPTION_EXECUTE_HANDLER) { return 0; }
}

void player_death_detour(uintptr_t self) {
    if (!ready.load(std::memory_order_acquire)) {
        if (original_player_death) original_player_death(self);
        return;
    }
    save::session().death_sequence.fetch_add(1, std::memory_order_relaxed);
    const auto now = GetTickCount64();
    const auto campaign=save::session().campaign_run.snapshot();
    if (campaign.restart_enabled) campaign_menu::menu().loaded(campaign.map.c_str(),campaign.stage_id);
    save::session().campaign_run.final_death(campaign_menu::menu().loaded_id());
    if (application_active.load(std::memory_order_acquire)) {
        application_deaths.fetch_add(1, std::memory_order_relaxed);
        // causal suppression: this true death belongs to the remote logical event
        record_native_death(SC_DEATHLINK_CAUSE_REMOTE, SC_DEATHLINK_PROTECTION_NONE, now);
    } else {
        record_native_death(SC_DEATHLINK_CAUSE_LOCAL, SC_DEATHLINK_PROTECTION_NONE, now);
    }
    if (original_player_death) original_player_death(self);
}

char extra_life_detour(uintptr_t entity, uintptr_t parm) {
    char consumed = 0;
    if (original_extra_life) consumed = original_extra_life(entity, parm);
    if (consumed && application_active.load(std::memory_order_acquire))
        application_extra_lives.fetch_add(1, std::memory_order_relaxed);
    return consumed;
}

bool valid_code_pointer(uintptr_t address) {
    return address >= image_base && address - image_base < image_size;
}

void trace_lethal_application(uint32_t error, bool damage_called, float health_before, float health_after,
                              const ApplicationOutcome& outcome) {
    const bool health_valid =
        health_before >= 0 && health_before <= 10000 && health_after >= 0 && health_after <= 10000;
    save::session().btrace.record(save::BStage::deathlink,
                                  error ? save::BStatus::refused : save::BStatus::succeeded,
                                  "native_lethal_application", 0,
                                  {{"damage_called", damage_called},
                                   {"health_before", health_valid ? static_cast<int>(health_before) : -10001},
                                   {"health_after", health_valid ? static_cast<int>(health_after) : -10001},
                                   {"health_valid", health_valid},
                                   {"true_death_delta", outcome.true_death},
                                   {"extra_life_delta", outcome.extra_life},
                                   {"protection", outcome.protection},
                                   {"native_exception", error}});
}

uint32_t apply_lethal(void*, uintptr_t p, ApplicationOutcome& outcome) {
    if (!p) return 1;
    uint32_t error = 0;
    float health_before = -10001, health_after = -10001;
    bool damage_called = false;
    __try {
      do {
        const auto typeinfo = reinterpret_cast<DamageTypeInfo>(image_base + rva_damage_typeinfo)();
        if (!typeinfo) { error = 2; break; }
        const auto decl = reinterpret_cast<FindDecl>(image_base + rva_find_decl)(typeinfo, LETHAL_DAMAGE_PATH, 0);
        if (!decl) { error = 3; break; }
        const auto vtable = *reinterpret_cast<uintptr_t**>(p);
        if (!vtable) { error = 4; break; }
        const auto damage = vtable[rva_player_damage_slot / 8];
        if (!valid_code_pointer(damage)) { error = 5; break; }
        const auto health = vtable[0x6e8 / 8];
        const auto read_health = valid_code_pointer(health) ? reinterpret_cast<PlayerHealth>(health) : nullptr;
        if (read_health) health_before = read_health(p);

        // one native damage application; extra life, saving throw and native invulnerability keep their normal interception paths
        float direction[3] = {0.0f, 0.0f, 1.0f};
        const auto before_deaths = application_deaths.load(std::memory_order_relaxed);
        const auto before_lives = application_extra_lives.load(std::memory_order_relaxed);
        application_active.store(true, std::memory_order_release);
        damage_called = true;
        reinterpret_cast<DamageCall>(damage)(p, 0, 0, decl + 0x90, lethal_damage_scale,
                                             reinterpret_cast<uintptr_t>(direction), 0);
        application_active.store(false, std::memory_order_release);
        if (read_health) health_after = read_health(p);
        outcome.true_death = application_deaths.load(std::memory_order_relaxed) - before_deaths;
        outcome.extra_life = application_extra_lives.load(std::memory_order_relaxed) - before_lives;
        const auto map = *reinterpret_cast<uintptr_t*>(engine_root + 0x50);
        if (!outcome.true_death && map &&
            (reinterpret_cast<Protection>(image_base + rva_protection)(map + 0x1ac338) ||
             reinterpret_cast<Protection>(image_base + rva_damage_immunity)(p + 0x26a08)))
            outcome.protection = SC_DEATHLINK_PROTECTION_OTHER;
      } while (false);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        application_active.store(false, std::memory_order_release);
        error = GetExceptionCode();
    }
    trace_lethal_application(error, damage_called, health_before, health_after, outcome);
    return error;
}

uint32_t force_death(void*, uintptr_t p, ApplicationOutcome& outcome) {
    if (!p) return 1;
    uint32_t error = 0;
    bool killed_called = false, dead_before = false, dead_after = false;
    __try {
      do {
        const auto is_dead = reinterpret_cast<char(*)(uintptr_t)>(image_base + rva_player_is_dead);
        dead_before = is_dead(p) != 0;
        if (dead_before) { error = 6; break; }
        const auto typeinfo = reinterpret_cast<DamageTypeInfo>(image_base + rva_damage_typeinfo)();
        if (!typeinfo) { error = 2; break; }
        const auto decl = reinterpret_cast<FindDecl>(image_base + rva_find_decl)(typeinfo, LETHAL_DAMAGE_PATH, 0);
        if (!decl) { error = 3; break; }
        const auto before_deaths = application_deaths.load(std::memory_order_relaxed);
        const auto before_lives = application_extra_lives.load(std::memory_order_relaxed);
        application_active.store(true, std::memory_order_release);
        killed_called = true;
        // enter killed after damage interception: native death state, hud, camera and scheduled death events are handled by the engine
        reinterpret_cast<void(*)(uintptr_t, uintptr_t, uintptr_t, uintptr_t)>(image_base + rva_player_killed)
            (p, 0, 0, decl + 0x90);
        application_active.store(false, std::memory_order_release);
        dead_after = is_dead(p) != 0;
        outcome.true_death = dead_after && application_deaths.load(std::memory_order_relaxed) > before_deaths;
        outcome.extra_life = application_extra_lives.load(std::memory_order_relaxed) - before_lives;
        if (outcome.extra_life) { outcome.true_death = 0; error = 7; }
      } while (false);
    } __except(EXCEPTION_EXECUTE_HANDLER) {
        application_active.store(false, std::memory_order_release);
        error = GetExceptionCode();
    }
    save::session().btrace.record(save::BStage::deathlink,
        error || !outcome.true_death ? save::BStatus::refused : save::BStatus::succeeded,
        "native_hardcore_death", 0,
        {{"killed_called", killed_called}, {"dead_before", dead_before}, {"dead_after", dead_after},
         {"true_death_delta", outcome.true_death}, {"extra_life_delta", outcome.extra_life},
         {"native_exception", error}});
    return error;
}

void player_death_detour_entry(uintptr_t self) {
    const auto lease = hook_set.enter(0);
    __try {
        if (!lease.committed) return reinterpret_cast<decltype(original_player_death)>(lease.original)(self);
        return player_death_detour(self);
    } __finally { hook_set.leave(lease); }
}

char extra_life_detour_entry(uintptr_t entity, uintptr_t parm) {
    const auto lease = hook_set.enter(1);
    __try {
        if (!lease.committed) return reinterpret_cast<decltype(original_extra_life)>(lease.original)(entity, parm);
        return extra_life_detour(entity, parm);
    } __finally { hook_set.leave(lease); }
}
void reload_checkpoint_entry() {
    const auto lease=hook_set.enter(2);
    __try {
        if (lease.committed && save::restart_checkpoint_reload()) return;
        reinterpret_cast<ReloadCheckpoint>(lease.original)();
    } __finally { hook_set.leave(lease); }
}

bool matches(engine::Memory& memory, const engine::Image& image, const native::Target& t) {
    std::array<uint8_t, 32> actual{};
    const auto rva = static_cast<uint32_t>(t.address - image.base);
    return image.contains(rva, actual.size(), IMAGE_SCN_MEM_EXECUTE | IMAGE_SCN_MEM_READ, 0) &&
        !memory.copy(t.address, actual.data(), actual.size()).reason && actual == t.bytes;
}
} // namespace

Calls calls{nullptr, player, apply_lethal, nullptr, force_death};

bool available() { return ready.load(std::memory_order_acquire); }
bool player_alive(uintptr_t p) {
    if (!p || !available()) return false;
    __try { return reinterpret_cast<char(*)(uintptr_t)>(image_base + rva_player_is_dead)(p) == 0; }
    __except(EXCEPTION_EXECUTE_HANDLER) { return false; }
}

bool admitted(const char* id) {
#ifdef SC_NATIVE_TESTING
    if (fixture_namespace[0]) return available() && !std::strcmp(id, fixture_namespace);
#endif
    return available() && save::session().state() == save::SessionState::admitted &&
        save::session().accepts_requests() && !std::memcmp(id, save::session().namespace_id().c_str(), 65);
}

bool death_sequence(const char* id, uint64_t& value) {
    value = 0;
    if (!id || !admitted(id)) return false;
    value = save::session().death_sequence.load(std::memory_order_relaxed);
    return true;
}

void tick_native() { save::session().campaign_run.restart_tick(GetTickCount64()); tick(calls); }

void execute_native(const sc_deathlink_request& request, sc_deathlink_result& out) {
    if (!admitted(request.namespace_id)) { out.outcome = SC_DEATHLINK_OUTCOME_UNAVAILABLE; return; }
    out.flags |= SC_DEATHLINK_FLAG_SHARED_STATE_BOUND;
    execute(request, out, calls);
}

#ifdef SC_NATIVE_TESTING
void test_terminal_death(bool remote) {
    const bool previous = application_active.exchange(remote);
    player_death_detour(0);
    application_active.store(previous);
}
char test_extra_life() {
    const auto previous=original_extra_life;
    original_extra_life=+[](uintptr_t,uintptr_t)->char { return 1; };
    const auto result=extra_life_detour(0,0);
    original_extra_life=previous; return result;
}
void use_fixture(Calls value, const char* id) {
    calls = value;
    std::memcpy(fixture_namespace, id, 65);
    ready.store(true, std::memory_order_release);
}
#endif

void install(const engine::Binding& binding, HANDLE stop) {
    image_base = binding.image.base;
    image_size = binding.image.size;
    engine_root = binding.root;

    engine::LocalMemory memory;
    const native::Target required[] = {
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[0].rva, builds::steam_20260818().deathlink[0].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[1].rva, builds::steam_20260818().deathlink[1].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[2].rva, builds::steam_20260818().deathlink[2].prefix),
    };
#ifdef SC_NATIVE_TESTING
    if (testing::real_hook_targets())
#endif
    for (const auto& t : required) if (!matches(memory, binding.image, t)) return;

    const auto deadline = native::validation_deadline();
    const native::Target hooks[] = {
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[3].rva, builds::steam_20260818().deathlink[3].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[4].rva, builds::steam_20260818().deathlink[4].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[5].rva, builds::steam_20260818().deathlink[5].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[6].rva, builds::steam_20260818().deathlink[6].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[7].rva, builds::steam_20260818().deathlink[7].prefix),
        native::target_from_hex(image_base + builds::steam_20260818().deathlink[8].rva, builds::steam_20260818().deathlink[8].prefix),
    };
    for (const auto& t : hooks) if (native::validate_target(memory, binding.image, t, stop, deadline)) return;
    hooks::HookSpec specs[3]{
        hooks::bind(image_base + rva_player_death, player_death_detour_entry, original_player_death),
        hooks::bind(image_base + rva_extra_life, extra_life_detour_entry, original_extra_life)};
    size_t count=2;
    if (save::session().campaign_run.snapshot().restart_enabled) {
        const auto& site=builds::steam_20260818().deathlink[9];
        const auto reload=native::target_from_hex(image_base + site.rva, site.prefix);
        if (native::validate_target(memory,binding.image,reload,stop,deadline)) return;
        specs[count++]=hooks::bind(reload.address,reload_checkpoint_entry,original_reload_checkpoint);
    }
    if (!hook_set.install(specs,count,stop)) return;
    ready.store(true, std::memory_order_release);
}

} // namespace sentinel::deathlink
