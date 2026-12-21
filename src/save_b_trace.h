// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#pragma once
#include <array>
#include <cstdint>
#include <initializer_list>
#include <mutex>
#include <string>
#include <string_view>
#include <windows.h>

namespace sentinel::save {
enum class BStage : size_t { session, profile_read, profile_output, profile_choice, profile_capture,
    profile_prepare, profile_publish, catalog, creation, difficulty, transition, checkpoint_factory,
    provider, sdk_prepare, sdk_submit, sdk_callback, sdk_result, readback_create, readback_prepare,
    readback_verify, continuity, resume, parser, startup_gate, native_start, bootstrap, root_layout,
    special_input, special_toggle, challenge_suppression, deathlink,
    start_logo, main_logo, mission_details, mission_counts, mission_rating, mission_challenges,
    dossier_counts, dossier_challenges, end_counts, boss_presentation, hud_challenges, end_challenges,
    mission_count_fields, end_count_fields, mission_count_rewrite,
    flame_physics, crystal_physics, flame_touch, crystal_touch, flame_filter, crystal_filter,
    flame_dispatch, crystal_dispatch, contact_observer, flame_start_touch, crystal_start_touch, flame_gate, crystal_gate, dossier_points,
    hud_found_fields, hud_score_init, hud_score_frame, combat_capture, combat_publication, enemy_runtime, hud_found_hub, encounter_rewards,
    native_frame_cost, enemy_wait_cost, native_frame_parts, enemy_motion_cost, enemy_population, chainsaw_state, chainsaw_input, weapon_hud_cost, native_observation, checkpoint_recovery,
    save_game_persist, leave_persist, next_map_persist, queued_persist, parser_stream, map_create_stream, map_load_stream,
    dispatched_persist, continue_selection, count };
inline constexpr const char* b_stage_names[]{"session", "profile_read", "profile_output", "profile_choice", "profile_capture",
    "profile_prepare", "profile_publish", "catalog", "creation", "difficulty", "transition", "checkpoint_factory",
    "provider", "sdk_prepare", "sdk_submit", "sdk_callback", "sdk_result", "readback_create", "readback_prepare",
    "readback_verify", "continuity", "resume", "parser", "startup_gate", "native_start", "bootstrap", "root_layout",
    "special_input", "special_toggle", "challenge_suppression", "deathlink",
    "start_logo", "main_logo", "mission_details", "mission_counts", "mission_rating", "mission_challenges",
    "dossier_counts", "dossier_challenges", "end_counts", "boss_presentation", "hud_challenges", "end_challenges",
    "mission_count_fields", "end_count_fields", "mission_count_rewrite",
    "flame_physics", "crystal_physics", "flame_touch", "crystal_touch", "flame_filter", "crystal_filter",
    "flame_dispatch", "crystal_dispatch", "contact_observer", "flame_start_touch", "crystal_start_touch", "flame_gate", "crystal_gate", "dossier_points",
    "hud_found_fields", "hud_score_init", "hud_score_frame", "combat_capture", "combat_publication", "enemy_runtime", "hud_found_hub", "encounter_rewards",
    "native_frame_cost", "enemy_wait_cost", "native_frame_parts", "enemy_motion_cost", "enemy_population", "chainsaw_state", "chainsaw_input", "weapon_hud_cost", "native_observation", "checkpoint_recovery",
    "save_game_persist", "leave_persist", "next_map_persist", "queued_persist", "parser_stream", "map_create_stream", "map_load_stream",
    "dispatched_persist", "continue_selection"};
static_assert(std::size(b_stage_names)==static_cast<size_t>(BStage::count));
enum class BStatus : uint32_t { entered=1, pending=2, succeeded=3, refused=4, blocked=5 };
struct BFact {
    const char* key=nullptr; int64_t value=0;
    BFact()=default;
    template<class T> BFact(const char* k,T v):key(k),value(static_cast<int64_t>(v)) {}
};
struct BEvent {
    uint64_t sequence=0,at_ms=0,operation=0; uintptr_t source=0;
    uint32_t thread=0; BStage stage=BStage::session; BStatus status=BStatus::entered;
    const char* predicate="not_observed"; std::array<BFact,16> facts{};
    std::string remote_file;
    bool matches(const BEvent& event) const {
        if (!sequence || status!=event.status || predicate!=event.predicate ||
            operation!=event.operation || source!=event.source || remote_file!=event.remote_file) return false;
        for (size_t i=0;i<facts.size();++i)
            if (facts[i].key!=event.facts[i].key || facts[i].value!=event.facts[i].value) return false;
        return true;
    }
};
struct BSnapshot {
    uint64_t sequence=0;
    std::array<BEvent,static_cast<size_t>(BStage::count)> stages{};
    BEvent first_failure{};
    std::array<char,260> confirmed_map{};
    std::array<BEvent,8> dispatched_jobs{};
    uint64_t dispatch_count=0;
};
class BTrace final {
public:
    void record(BStage stage,BStatus status,const char* predicate,uint64_t operation=0,
            std::initializer_list<BFact> facts={},uintptr_t source=0,std::string_view confirmed_map={},
            std::string_view remote_file={}) {
        record_fields(stage,status,predicate,operation,facts.begin(),facts.size(),source,confirmed_map,remote_file);
    }
    void record_fields(BStage stage,BStatus status,const char* predicate,uint64_t operation,
            const BFact* facts,size_t fact_count,uintptr_t source=0,std::string_view confirmed_map={},
            std::string_view remote_file={}) {
        std::lock_guard<std::mutex> lock(mutex_);
        auto& previous=value_.stages[static_cast<size_t>(stage)];
        BEvent next{}; next.stage=stage; next.status=status; next.predicate=predicate;
        next.remote_file=remote_file;
        next.operation=operation; next.source=source; size_t count=0;
        if (stage==BStage::dispatched_persist) next.operation=++value_.dispatch_count;
        while(count<fact_count && count<next.facts.size()) { next.facts[count]=facts[count]; ++count; }
        bool same=previous.matches(next);
        if (stage==BStage::continue_selection) {
            const auto map=confirmed_map.substr(0,value_.confirmed_map.size()-1);
            same &= map==value_.confirmed_map.data();
            map.copy(value_.confirmed_map.data(),map.size());
            value_.confirmed_map[map.size()]=0;
        }
        if(same) return;
        next.sequence=++value_.sequence; next.at_ms=GetTickCount64(); next.thread=GetCurrentThreadId(); previous=next;
        if (stage==BStage::dispatched_persist) value_.dispatched_jobs[(next.operation-1)%value_.dispatched_jobs.size()]=next;
        if(status==BStatus::refused && !value_.first_failure.sequence) value_.first_failure=next;
    }
    BSnapshot snapshot() const { std::lock_guard<std::mutex> lock(mutex_); return value_; }
private:
    mutable std::mutex mutex_; BSnapshot value_{};
};
}
