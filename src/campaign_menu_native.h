#pragma once
#include "engine_observer.h"
#include "native_target.h"
#include "sentinel_campaign_menu.h"
#include "sentinel_evidence.h"
#include <string>
#ifdef SC_NATIVE_TESTING
#include <MinHook.h>
#endif

namespace sentinel::save { struct CampaignSnapshot; }
namespace sentinel::campaign_menu {
enum class ContinueAction { checkpoint, wait, master_level, choose_mission, restart };
struct ContinueTarget { ContinueAction action; uint32_t stage_id=0; };
ContinueTarget continue_target(const save::CampaignSnapshot&);
void trace_continue(const save::CampaignSnapshot&,ContinueTarget,bool selected);
bool master_continue_request(uintptr_t request,uint32_t stage_id,std::string& destination);
uint32_t room_checkpoint_stage(const save::CampaignSnapshot&);
bool room_master_stage(uint32_t stage,const std::string& map);
// check the bindings before the domain hooks patch shared functions
bool install(const engine::Binding&,HANDLE stop);
bool validate_native_targets(save::Installation&,engine::Memory&,const engine::Image&,
                             HANDLE,const std::array<native::Target,46>&);
bool available();
sc_mission_access_result observe_access(const sc_mission_access_request&);
sc_campaign_reward mastery_reward(const char* perk);
void reward_scroll(uintptr_t text);
void present_campaign_actions(uintptr_t screen, bool entered);
void pump_campaign(uintptr_t screen, void (*pump)(uintptr_t));
bool mission_request(uintptr_t request, std::string& destination, uint32_t* stage_id=nullptr);
bool request_map(uintptr_t request, const std::string& map);
bool checkpoint_request(uintptr_t request,uint32_t stage_id);
bool master_descriptor_declaration(uint32_t stage_id,const std::string& map,uintptr_t& declaration);
uint32_t descriptor_stage(uintptr_t descriptor,const std::string& map,uint32_t variant);
uintptr_t restart_load_request();
bool restart_mission_request(uintptr_t request,std::string& destination,uint32_t* stage_id=nullptr);
struct MeterDiagnostics {
    uint64_t update_ticks{0};
    uint64_t update_suppressed{0};
    uint64_t update_delegated{0};
    uintptr_t published_ptr{0};
    uint64_t retire_count{0};
};
MeterDiagnostics meter_diagnostics();
#ifdef SC_NATIVE_TESTING
bool test_install_hooks(const std::array<native::Target,46>&,decltype(&MH_EnableHook));
bool test_hud_score_root();
bool test_physical_completion_edges();
bool test_question_material();
bool test_stage_presentation(uint32_t stage,bool end=false);
struct NativeCalls {
    void (*populate)(uintptr_t,uintptr_t);
    void (*focus)(uintptr_t);
    void (*load)(uintptr_t,int);
    bool (*available)(uintptr_t);
    void (*update)(uintptr_t);
    void (*string_init)(uintptr_t);
    void (*string_assign)(uintptr_t,const char*);
    bool (*completed)(uintptr_t,uintptr_t);
    void (*list_assign)(uintptr_t,uintptr_t);
    void (*details_update)(uintptr_t);
    void (*widget_state)(uintptr_t,int);
    void (*root_navigation)(uintptr_t,uint8_t);
    void (*root_campaign)(uintptr_t,uintptr_t);
    uintptr_t (*campaign_definitions)();
    void (*sprite_changed)(uintptr_t);
    void (*meter_allocate)(uintptr_t,uintptr_t,uintptr_t);
    void (*sprite_visibility)(uintptr_t,uint32_t,uint32_t);
    void (*meter_update)(uintptr_t);
    void (*campaign_pump)(uintptr_t);
    uintptr_t (*find_decl)(uintptr_t,const char*,int);
};
void test_calls(const NativeCalls&);
void test_populate(uintptr_t,uintptr_t);
void test_focus(uintptr_t);
void test_details_update(uintptr_t);
void test_load(uintptr_t,int);
void test_update(uintptr_t);
void test_root_navigation(uintptr_t,uint8_t);
void test_root_campaign(uintptr_t,uintptr_t);
void test_campaign_pump(uintptr_t);
void test_meter_allocate(uintptr_t,uintptr_t,uintptr_t);
void test_sprite_visibility(uintptr_t,uint32_t,uint32_t);
void test_meter_update(uintptr_t);
#endif
}
