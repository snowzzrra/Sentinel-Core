#pragma once
#include "campaign_menu.h"
#include "campaign_stages_generated.h"
#include "sentinel_automap.h"
#include "save_session.h"
#include "startup_log.h"
#include <cstdio>
#include <cstring>

namespace sentinel::native::automap_diag {
#include "automap_catalog.h"
constexpr char prefix[] = "ap_automap_location_";
inline uint32_t location_id(const char* name) {
    if (std::strncmp(name, prefix, sizeof(prefix)-1)) return 0;
    const auto* digits = name + sizeof(prefix)-1;
    if (std::strlen(digits) != 7) return 0;
    uint32_t id = 0;
    for (unsigned i = 0; i < 7; ++i) {
        if (digits[i] < '0' || digits[i] > '9') return 0;
        id = id * 10 + static_cast<uint32_t>(digits[i] - '0');
    }
    return id;
}

inline bool arena_id(uint32_t id) { return id >= 7772700 && id <= 7774999; }
inline bool master_id(uint32_t id) {
    // master_levels.json allocates separate pickup and arena blocks.
    return (id >= 7772100 && id <= 7772399) || (id >= 7772700 && id <= 7772999);
}
enum Observation : uint8_t { seen = 1, matched = 2, revealed = 4, hidden = 8, state_refused = 16, inactive = 32, already_collected = 64 };
struct Pass {
    uint8_t ids[SC_AUTOMAP_LOCATION_BITS]{};
    unsigned scanned{}, helpers{};
    void entry(const char* name, uint32_t id, uint8_t outcome) {
        if (std::strncmp(name, prefix, sizeof(prefix)-1)) return;
        ++helpers;
        const auto bit = id - SC_AUTOMAP_LOCATION_BASE;
        if (bit < sizeof(ids)) ids[bit] |= seen | outcome;
    }
};
struct Counts {
    unsigned requested{}, checked{}, matched_ids{}, revealed_ids{}, hidden_ids{}, other_variant_matches{}, foreign{}, samples{};
    char reasons[220]{};
    void sample(uint32_t id, const char* reason) {
        if (samples >= 5) return;
        const auto used = std::strlen(reasons);
        std::snprintf(reasons + used, sizeof(reasons) - used, "%s%u=%s", samples ? "," : "", id, reason);
        ++samples;
    }
};
inline void count_marker(Counts& counts, uint32_t id, uint8_t value, bool complete) {
    ++counts.requested;
    counts.matched_ids += (value & matched) != 0;
    counts.revealed_ids += (value & revealed) != 0;
    counts.hidden_ids += (value & hidden) != 0;
    if (value & (revealed | hidden)) return;
    if (value & inactive) counts.sample(id, "inactive_reveal_failed");
    else if (value & already_collected) counts.sample(id, "collected_while_unchecked");
    else if (value & state_refused) counts.sample(id, "state_not_verified");
    else if (complete) counts.sample(id, "no_readable_entry");
}
struct Stage { uint32_t id{}, variant{}; };
inline Stage current_stage(const char* map) {
    const auto campaign = save::session().campaign_run.snapshot();
    const auto* stage = campaign_menu::stage_route(campaign.stage_id);
    if (campaign.map_active && campaign.map == map) {
        if (!stage) return {campaign.stage_id, campaign.native_subtype};
        if (!std::strcmp(stage->map, map)) return {stage->id, stage->variant};
    }
    stage = campaign_menu::stage_route(campaign_menu::menu().loaded_id());
    if (stage && !std::strcmp(stage->map, map)) return {stage->id, stage->variant};
    return {};
}
inline Counts summarize(const Pass& pass, const char* map, Stage stage,
                        const sc_automap_request& request, bool complete) {
    Counts counts;
    for (const auto& marker : automap_markers) {
        const auto bit = marker.location - SC_AUTOMAP_LOCATION_BASE;
        const auto value = pass.ids[bit];
        if (std::strcmp(marker.map, map)) {
            if (value & seen) { ++counts.foreign; counts.sample(marker.location, "different_catalog_map"); }
            continue;
        }
        if (stage.variant && master_id(marker.location) != (stage.variant == 6)) {
            counts.other_variant_matches += (value & matched) != 0;
            continue;
        }
        counts.checked += (request.checked_locations[bit/64] >> (bit%64)) & 1u;
        count_marker(counts, marker.location, value, complete);
    }
    return counts;
}
inline void report(const Pass& pass, const char* map, uint64_t generation, const sc_automap_request& request, const char* result) noexcept {
    try {
        const auto stage = current_stage(map);
        const auto counts = summarize(pass, map, stage, request, !std::strcmp(result, "complete"));
        startup_log::map_event(startup_log::MapEvent::automap,
            "AP_AUTOMAP map=%s generation=%llu revision=%llu stage=%u variant=%u scan=%s scanned=%u helpers=%u "
            "catalog_requested=%u requested_checked=%u matched=%u revealed=%u hidden_checked=%u other_variant_matches=%u foreign_ids=%u samples=%s",
            map, generation, request.revision, stage.id, stage.variant, result, pass.scanned,
            pass.helpers, counts.requested, counts.checked, counts.matched_ids, counts.revealed_ids, counts.hidden_ids,
            counts.other_variant_matches, counts.foreign, counts.reasons);
    } catch (...) {}
}
struct Survey {
    uint64_t generation{}, since{};
    sc_automap_request request{};
    uintptr_t keys{}, values{};
    int count{};
    unsigned records{};
    bool collecting{}, done{};
    Pass pass{};
    void finish(const char* map, const char* result) {
        __try { report(pass, map, generation, request, result); }
        __except(EXCEPTION_EXECUTE_HANDLER) {}
        collecting = false; done = true; ++records;
    }
    void publication(const char* map, uint64_t load, const sc_automap_request& accepted) {
        if (generation != load) { generation = load; request.revision = 0; records = 0; }
        if (request.revision == accepted.revision || records >= 32) return;
        if (request.revision && !done) finish(map, "superseded");
        request = accepted; since = GetTickCount64();
        pass = {}; collecting = false; done = false;
        if (!accepted.known && records < 32) finish(map, "bitmap_unknown");
    }
    Pass* begin(uint32_t cursor, uintptr_t k, uintptr_t v, int n) {
        if (done || records >= 32) return nullptr;
        if (!n && GetTickCount64() - since < 1000) return nullptr;
        if (keys != k || values != v || count != n || !cursor) {
            collecting = !cursor; pass = {}; keys = k; values = v; count = n;
        }
        return collecting ? &pass : nullptr;
    }
    void fault(const char* map) {
        if (!done && records < 32) finish(map, "native_read_failed");
    }
};
}
