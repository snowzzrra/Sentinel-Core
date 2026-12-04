#include "engine/builds/build_descriptor.h"
// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#include "save_campaign_native.h"
#include "fast_travel.h"
#include "campaign_menu.h"
#include "campaign_stages_generated.h"
#include "campaign_menu_native.h"
#include "save_session.h"
#include "save_provider.h"
#include "save_catalog.h"
#include "save_write.h"
#include "native_runtime.h"
#include "native_target.h"
#include "enemy_checkpoint_native.h"
#include "commands_native.h"
#include "save_hook_call.h"
#include "save_native_hooks.h"
#include <atomic>
#include <cstring>
#include <intrin.h>

namespace sentinel::save {
extern "C" void sc_dispatch_checkpoint();
extern "C" uintptr_t sc_dispatch_store;
uintptr_t sc_dispatch_store=0;
namespace {
uintptr_t image=0, root=0;
constexpr uint32_t dispatch_rva=0x66af88;
void* removed_dispatch=nullptr;
MH_STATUS WINAPI disable_campaign_hook(void* site) {
    if (!drain_native_startup()) return MH_ERROR_MEMORY_PROTECT;
    if (site!=reinterpret_cast<void*>(image+dispatch_rva)) return MH_DisableHook(site);
    // removing the enabled site remaps suspended relay PCs before MinHook frees the relay
    const auto status=MH_RemoveHook(site);
    if (status==MH_OK) removed_dispatch=site;
    return status;
}
MH_STATUS WINAPI remove_campaign_hook(void* site) {
    if (site==removed_dispatch) {
        removed_dispatch=nullptr;
        return MH_OK;
    }
    return drain_native_startup() ? MH_RemoveHook(site) : MH_ERROR_MEMORY_PROTECT;
}
hooks::HookSet campaign_hooks("save_campaign",
                              {MH_CreateHook, MH_EnableHook, disable_campaign_hook, remove_campaign_hook},
                              &session().installation, 4);
void* campaign_originals[12]{};
bool prior_campaign=false;
using NewGame=void(*)(uintptr_t,uint32_t,uint8_t);
using NewInternal=void(*)(uintptr_t,uint32_t,uint8_t,uint32_t);
using LoadGame=void(*)(uintptr_t,uintptr_t);
using ParseGame=uint64_t(*)(SaveReference*,uintptr_t,uintptr_t,uintptr_t);
using SetCvar=uint64_t(*)(uintptr_t,const char*,uint8_t);
using SetInteger=void(*)(uintptr_t,uint32_t,uint8_t);
using CampaignAction=uint64_t(*)(uintptr_t,uintptr_t);
using CampaignPump=void(*)(uintptr_t);
using CampaignDevMenu=void(*)(uintptr_t);
using SelectedSlot=uint32_t(*)(uintptr_t);
using SelectSlot=void(*)(uintptr_t,uint32_t);
using Menu=uintptr_t(*)();
NewGame original_new=nullptr; NewInternal original_internal=nullptr;
LoadGame original_load=nullptr; ParseGame original_parse=nullptr; SetCvar original_cvar=nullptr;
CampaignAction original_action=nullptr;
CampaignPump original_pump=nullptr;
CampaignDevMenu original_devmenu=nullptr;
SelectedSlot selected_slot=nullptr; SelectSlot select_slot=nullptr; Menu main_menu=nullptr;
SetInteger set_integer=nullptr;
thread_local bool navigation_owned=false;
std::atomic<bool> continue_waiting{false};
constexpr uint32_t continue_command=1, choose_mission_command=2;
using SpawnRead=bool(*)(uintptr_t,uintptr_t,uintptr_t,uint32_t);
using SpawnSerialize=void(*)(uintptr_t,uintptr_t);
SpawnRead spawn_read=nullptr;
SpawnSerialize spawn_serialize=nullptr;
bool (*assign_request_map)(uintptr_t,const std::string&)=campaign_menu::request_map;
engine::LocalMemory memory;
template<class T> bool read(uintptr_t p,size_t offset,T& out) {
    uintptr_t at=0; return engine::add(p,offset,sizeof(out),at) && !memory.copy(at,&out,sizeof(out)).reason;
}
bool name(uintptr_t p,size_t offset,std::string& value) {
    NativeString text{}; char bytes[260]{};
    if (!read(p,offset,text) || !text.data || text.length<=0 || text.length>=260 ||
        memory.copy(reinterpret_cast<uintptr_t>(text.data),bytes,static_cast<size_t>(text.length)+1).reason ||
        bytes[text.length] || std::memchr(bytes,0,static_cast<size_t>(text.length))) return false;
    value.assign(bytes,static_cast<size_t>(text.length)); return true;
}
void set_difficulty() {
    const auto wanted=session().campaign_run.snapshot().difficulty;
    session().btrace.record(BStage::difficulty,BStatus::entered,"native_set_integer_enter",0,{{"expected",wanted}});
    set_integer(image+0x45f8590,wanted,1);
    session().btrace.record(BStage::difficulty,BStatus::succeeded,"native_set_integer_returned",0,{{"expected",wanted}});
}
bool effective_difficulty(uintptr_t map,int32_t& value) {
    // Native getter RVA 0x699e50 is a leaf without .pdata. Observe the
    // supported-build fields; do not relax executable entry validation or
    // introduce a call to an unvalidated native boundary.
    uintptr_t setting=0, override_data=0; uint32_t mode=0;
    auto unavailable=[&](const char* predicate) {
        session().btrace.record(BStage::difficulty,BStatus::pending,predicate,0,{{"value",value},{"mode",mode}},map); return false;
    };
    if (!read(image+0x45f8590,0,setting)) return unavailable("difficulty_setting_pointer_unreadable");
    if (!setting) return unavailable("difficulty_setting_pointer_null");
    if (!read(setting,8,value)) return unavailable("difficulty_setting_value_unreadable");
    if (!read(map,0xafbd8,mode)) return unavailable("difficulty_map_mode_unreadable");
    if (mode-1u<4) {
        if (!read(map,0xafc00,override_data)) return unavailable("difficulty_map_override_unreadable");
        if (override_data && value>1) {
            value=1; session().btrace.record(BStage::difficulty,BStatus::succeeded,"effective_difficulty_override",0,{{"value",value},{"mode",mode}},map); return true;
        }
    }
    if (value<0 && !read(map,0xaf368,value)) return unavailable("difficulty_map_fallback_unreadable");
    session().btrace.record(BStage::difficulty,BStatus::succeeded,"effective_difficulty_observed",0,{{"value",value},{"mode",mode}},map); return true;
}
static bool clean_creation_lifetime(Session& owner, const sc_native_snapshot& lifetime, bool menu_lifetime) {
    return !prior_campaign && menu_lifetime && !lifetime.depth && !lifetime.event_gap_count &&
        !lifetime.history_overwritten && lifetime.game_state == 0 && (owner.inspect().flags & SC_SAVE_SESSION_STARTUP_QUALIFIED);
}
void new_game(uintptr_t menu,uint32_t requested,uint8_t extra_life) {
    session().btrace.record(BStage::creation,BStatus::entered,"native_new_game_enter",0,
        {{"navigation_owned",navigation_owned},{"requested",requested},{"extra_life",extra_life}},menu);
    if (!navigation_owned || extra_life || requested>3) {
        session().btrace.record(BStage::creation,BStatus::refused,"ap_new_game_navigation_or_mode_invalid",0,
            {{"navigation_owned",navigation_owned},{"requested",requested},{"extra_life",extra_life}},menu);
        session().campaign_run.refuse("ap_new_game_navigation_or_mode_invalid"); return;
    }
    auto& owner=session(); ProfileChoice choice{}; NativeCampaignCatalog catalog; uintptr_t remote=0; std::string prefix;
    const auto lifetime=native::inspect();
    uint32_t menu_state=UINT32_MAX;
    const bool menu_observed=read(root,0x44,menu_state) && menu_state==SC_GAME_MAIN_MENU;
    const bool menu_lifetime=lifetime.lifecycle==SC_LIFETIME_MENU ||
        (lifetime.lifecycle==SC_LIFETIME_UNOBSERVED && menu_observed);
    const bool lifetime_clean=clean_creation_lifetime(owner, lifetime, menu_lifetime);
    const bool prefix_read=lifetime_clean && read_campaign_prefix(memory,image,prefix);
    const bool catalog_read=prefix_read && prefix=="GAME-" && read_native_catalog(owner,memory,"GAME-",catalog,remote);
    const bool clean=catalog_read && catalog.slots.empty();
    owner.btrace.record(BStage::creation,BStatus::entered,"native_creation_history_observed",0,
        {{"prior_campaign",prior_campaign},{"lifecycle",lifetime.lifecycle},{"depth",lifetime.depth},{"event_gap_count",lifetime.event_gap_count},
         {"history_overwritten",lifetime.history_overwritten},{"game_state",lifetime.game_state},{"menu_observed",menu_observed},
         {"lifetime_clean",lifetime_clean},
         {"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"},{"catalog_read",catalog_read},{"slot_count",catalog.slots.size()},{"clean",clean}},menu);
    if (!owner.profile_choice(choice)) {
        owner.btrace.record(BStage::creation,BStatus::refused,"new_game_profile_choice_unavailable",0,
            {{"session_state",owner.state()},{"session_fault",owner.fault()}},menu); return;
    }
    // keep exact native history inputs before campaign's narrower selection checks
    if (!clean) owner.btrace.record(BStage::creation,BStatus::refused,"native_creation_history_not_clean",0,
        {{"prior_campaign",prior_campaign},{"lifecycle",lifetime.lifecycle},{"menu_observed",menu_observed},
         {"depth",lifetime.depth},{"event_gap_count",lifetime.event_gap_count},
         {"history_overwritten",lifetime.history_overwritten},{"game_state",lifetime.game_state},{"lifetime_clean",lifetime_clean},
         {"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"},{"catalog_read",catalog_read},{"slot_count",catalog.slots.size()}},menu);
    if (!owner.campaign_run.begin_create(clean,choice.name.data(),choice.index,catalog.slots.empty())) return;
    set_difficulty();
    owner.btrace.record(BStage::creation,BStatus::entered,"native_new_game_call",0,{{"difficulty",owner.campaign_run.snapshot().difficulty}},menu);
    original_new(menu,owner.campaign_run.snapshot().difficulty,0);
    owner.btrace.record(BStage::creation,BStatus::succeeded,"native_new_game_returned",0,{{"session_state",owner.state()},{"session_fault",owner.fault()}},menu);
}
void create_from_action(uintptr_t screen) {
    // Exact case3 of Campaign::HandleAction_Impl: retain native slot selection
    // before entering NewGame. NewGame retains its permission/task/ref ownership;
    // the skipped screen only supplies the ordinary difficulty argument.
    session().btrace.record(BStage::creation,BStatus::entered,"native_selected_slot_call",0,{},screen);
    uint32_t state=0;
    const auto slot=read(screen,0x108,state) && state==2 ? 0u : selected_slot(screen);
    if (slot!=0) {
        session().btrace.record(BStage::creation,BStatus::refused,"ap_new_game_slot_not_prospective",0,{{"actual_slot",slot},{"expected_slot",0}},screen);
        session().campaign_run.refuse("ap_new_game_slot_not_prospective"); return;
    }
    session().btrace.record(BStage::creation,BStatus::entered,"native_main_menu_call",0,{{"slot",slot}});
    const auto menu=main_menu();
    if (!menu) {
        session().btrace.record(BStage::creation,BStatus::refused,"native_menu_unavailable",0,{{"menu_present",false}});
        session().campaign_run.refuse("native_menu_unavailable"); return;
    }
    session().btrace.record(BStage::creation,BStatus::entered,"native_select_slot_call",0,{{"slot",slot}},menu);
    select_slot(menu,slot);
    session().btrace.record(BStage::creation,BStatus::succeeded,"native_select_slot_returned",0,{{"slot",slot}},menu);
    new_game(menu,session().campaign_run.snapshot().difficulty,0);
}
void invoke_navigation(uintptr_t screen) {
    navigation_owned=true;
    __try { create_from_action(screen); }
    __finally { navigation_owned=false; }
}
uint64_t continue_from_files(uintptr_t screen,uintptr_t action,uintptr_t flags,uint8_t previous) {
    // ContinueGame 14174d810 otherwise uses its cached campaignSpawnInfo only.
    // Its native cold path retains the permission future and ordinary reader.
    auto* value=reinterpret_cast<uint8_t*>(flags);
    *value=static_cast<uint8_t>(*value|0x10);
    uint64_t result=1;
    __try { result=original_action(screen,action); }
    __finally { *value=static_cast<uint8_t>((*value&~0x10)|(previous&0x10)); }
    return result;
}
static bool read_slot_action(uintptr_t action, uint32_t& kind, uint32_t& count, uint32_t& tag, uint32_t& value) {
    uintptr_t arguments = 0;
    return read(action, 0, kind) && kind == 1 && read(action, 0x10, count) && count &&
        read(action, 8, arguments) && read(arguments, 0, tag) && tag == 5 && read(arguments, 8, value);
}
static uint64_t slot_command(uintptr_t screen,uint32_t command,CampaignAction dispatch) {
    const uint64_t argument[]={5,command};
    const uint64_t action[]={1,reinterpret_cast<uintptr_t>(argument),1,0};
    return dispatch(screen,reinterpret_cast<uintptr_t>(action));
}
static uint64_t continue_campaign_action(uintptr_t screen, uintptr_t action) {
    uint32_t game_state=UINT32_MAX; uintptr_t game=0; uint8_t flags=0;
    if (!session().accepts_requests() || !read(root,0x44,game_state) || game_state!=SC_GAME_MAIN_MENU ||
        !read(image+0x45f7370,0,game) || (game && !read(game,0x1968,flags))) return 1;
    auto& campaign=session().campaign_run;
    const auto snapshot=campaign.snapshot();
    const auto target=campaign_menu::continue_target(snapshot);
    campaign_menu::trace_continue(snapshot,target,true);
    if (target.action==campaign_menu::ContinueAction::wait) {
        continue_waiting.store(true);
        return 1;
    }
    continue_waiting.store(false);
    if (target.action==campaign_menu::ContinueAction::choose_mission)
        return slot_command(screen,choose_mission_command,original_action);
    return game?continue_from_files(screen,action,game+0x1968,flags):original_action(screen,action);
}
static bool new_campaign_action(uint32_t value, uint32_t screen_state) {
    return value == 3 || (value == 0 && screen_state == 2 && !session().campaign_run.snapshot().resumed);
}
uint64_t campaign_action(uintptr_t screen,uintptr_t action) {
    if (!session().campaign_run.enabled()) return original_action(screen,action);
    uint32_t kind=0,count=0,tag=0,value=0;
    uint32_t screen_state=0;
    read(screen,0x108,screen_state);
    const bool slot_action=read_slot_action(action,kind,count,tag,value);
    if (slot_action || kind==0xf) continue_waiting.store(false);
    if (screen_state==2 && slot_action && value==continue_command) {
        session().campaign_run.cancel_menu_save();
        return continue_campaign_action(screen, action);
    }
    // native state2 back returns to slots; state1 back exits to the parent
    if (kind==0xf && screen_state==2 && session().accepts_requests()) {
        *reinterpret_cast<uint32_t*>(screen+0x108)=1;
        return original_action(screen,action);
    }
    // empty-slot newgame is value3; ordinary fresh-campaign newgame is value0. keep every unrelated native action and vanilla screen path
    if (!slot_action || !new_campaign_action(value, screen_state)) return original_action(screen,action);
    session().btrace.record(BStage::creation,BStatus::entered,"new_game_action_observed",0,
        {{"kind",kind},{"count",count},{"tag",tag},{"value",value},{"accepting",session().accepts_requests()},
         {"navigation_owned",navigation_owned},{"armed",session().campaign_run.snapshot().phase=="armed"}},screen);
    if (!session().accepts_requests() || navigation_owned || session().campaign_run.snapshot().phase!="armed") {
        session().btrace.record(BStage::creation,BStatus::blocked,"new_game_action_already_owned_or_unavailable",0,
            {{"accepting",session().accepts_requests()},{"navigation_owned",navigation_owned},{"armed",session().campaign_run.snapshot().phase=="armed"}},screen); return 1;
    }
    invoke_navigation(screen);
    return 1; // consume this explicit new game action before navigation to difficulty
}
void select_campaign_slot(uintptr_t menu) {
    navigation_owned=true;
    __try { select_slot(menu,0); }
    __finally { navigation_owned=false; }
}
void campaign_pump(uintptr_t screen) {
    uint32_t next=0,before=0;
    read(screen,0x108,before);
    if (session().campaign_run.enabled() && session().accepts_requests() &&
        read(screen,0x10c,next) && next==1) {
        // Native state1 follows catalog readiness. State2 owns the ordinary
        // Continue/NewGame/Mission Select widgets and their native focus states.
        const auto menu=main_menu();
        if (!menu) { session().campaign_run.refuse("native_menu_unavailable"); return; }
        select_campaign_slot(menu);
        *reinterpret_cast<uint32_t*>(screen+0x10c)=2;
        session().btrace.record(BStage::creation,BStatus::succeeded,"single_campaign_actions_requested",0,{{"slot",0}},screen);
    }
    campaign_menu::pump_campaign(screen,original_pump);
    campaign_menu::present_campaign_actions(screen,before!=2 || next==1);
    uint32_t state=0;
    if (continue_waiting.load() && read(screen,0x108,state) && state==2)
        slot_command(screen,continue_command,continue_campaign_action);
}
void invoke_bootstrap_devmenu(uintptr_t arguments,uintptr_t previous) {
    auto* option=reinterpret_cast<const char**>(arguments+0x10);
    *option="devmenuoption/ap_unified_campaign";
    __try { original_devmenu(arguments); }
    __finally { *option=reinterpret_cast<const char*>(previous); }
}
void devmenu_command(uintptr_t arguments) {
    const auto campaign=session().campaign_run.snapshot();
    if (!campaign.enabled || campaign.resumed || campaign.phase!="native_start_queued") {
        original_devmenu(arguments); return;
    }
    constexpr char expected[]="devmenuoption/new_campaign", mode[]="newCampaign";
    char actual[sizeof(expected)]{}, actual_mode[sizeof(mode)]{};
    uint32_t count=0; uintptr_t option=0, trailing=0;
    if (!session().accepts_requests() || !read(arguments,0,count) || count!=5 ||
        !read(arguments,0x10,option) || !read(arguments,0x28,trailing) ||
        memory.copy(option,actual,sizeof(actual)).reason || memory.copy(trailing,actual_mode,sizeof(actual_mode)).reason ||
        std::memcmp(actual,expected,sizeof(expected)) || std::memcmp(actual_mode,mode,sizeof(mode))) {
        session().campaign_run.refuse("native_bootstrap_devmenu_mismatch",BStage::creation); return;
    }
    session().btrace.record(BStage::bootstrap,BStatus::entered,"fortress_devmenu_enter",0,{{"argc",count}},arguments);
    // Preserve the native command's launch mode/newCampaign initialization.
    // Its room-authored DevMenu entry supplies Fortress layers and DevInv before
    // the loader constructs its map request; no late destination-only rewrite.
    invoke_bootstrap_devmenu(arguments,option);
    session().btrace.record(BStage::bootstrap,BStatus::succeeded,"fortress_devmenu_returned",0,{{"argc",count}},arguments);
}
void new_internal(uintptr_t menu,uint32_t difficulty,uint8_t extra_life,uint32_t policy) {
    std::string prefix;
    const bool prefix_read=read_campaign_prefix(memory,image,prefix);
    session().btrace.record(BStage::creation,BStatus::entered,"native_new_internal_enter",0,
        {{"difficulty",difficulty},{"extra_life",extra_life},{"policy",policy},{"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"}},menu);
    if (!prefix_read || prefix!="GAME-") {
        session().btrace.record(BStage::creation,BStatus::refused,"base_campaign_required",0,
            {{"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"}},menu);
        session().campaign_run.refuse("base_campaign_required",BStage::creation); return;
    }
    if (!session().campaign_run.start_internal(difficulty,extra_life!=0)) return;
    // Native StartNewGameInternal can return normally without queuing a map.
    // Retain its input separately from repeated menu actions in the capture.
    uintptr_t profile=0,manager=0; std::string slot; uint32_t slot_index=UINT32_MAX;
    const bool profile_read=read(image+0x47ddb68,0,profile) && read(profile,0x18,profile) &&
        read(profile,8,profile) && read(profile,8,profile) && read(profile,8,profile) && profile;
    const bool slot_read=profile_read && name(profile,0x12350,slot) && read(profile,0x1234c,slot_index);
    const bool manager_read=read(image+0x45f4228,0,manager) && manager;
    const auto trace_start=[&](BStatus status,const char* predicate) {
        session().btrace.record(BStage::native_start,status,predicate,0,
            {{"profile_read",profile_read},{"slot_read",slot_read},{"slot_length",slot.size()},
             {"slot_is_autosave0",slot=="AUTOSAVE0"},{"slot_index",slot_index},{"manager_read",manager_read},
             {"difficulty",difficulty},{"entry_index",policy}},menu);
    };
    trace_start(BStatus::entered,"native_start_internal_enter");
    session().btrace.record(BStage::creation,BStatus::entered,"native_new_internal_call",0,
        {{"difficulty",difficulty},{"extra_life",extra_life},{"policy",policy}},menu);
    original_internal(menu,difficulty,extra_life,policy);
    trace_start(BStatus::succeeded,"native_start_internal_returned");
    session().btrace.record(BStage::creation,BStatus::succeeded,"native_new_internal_returned",0,
        {{"session_state",session().state()},{"session_fault",session().fault()}},menu);
}
campaign_menu::ContinueTarget load_target(uint32_t subtype,bool death_reload,const CampaignSnapshot& snapshot) {
    using campaign_menu::ContinueAction;
    const bool explicit_mission=snapshot.menu_stage_id && (subtype==2 || subtype==6);
    if (death_reload || (explicit_mission && snapshot.restart_pending)) return {ContinueAction::restart,snapshot.restart_stage_id};
    if (explicit_mission) return {ContinueAction::checkpoint};
    return campaign_menu::continue_target(snapshot);
}
bool select_load_request(campaign_menu::ContinueTarget target,uintptr_t request,std::string& destination,uint32_t& stage_id) {
    const auto route=campaign_menu::stage_route(target.stage_id);
    if (target.action==campaign_menu::ContinueAction::checkpoint && route && route->variant==6) return true;
    if (target.action==campaign_menu::ContinueAction::restart)
        return campaign_menu::restart_mission_request(request,destination,&stage_id);
    if (target.action!=campaign_menu::ContinueAction::master_level)
        return campaign_menu::mission_request(request,destination,&stage_id);
    stage_id=target.stage_id;
    return campaign_menu::master_continue_request(request,stage_id,destination);
}
void load_game(uintptr_t self,uintptr_t request,bool death_reload=false) {
    std::string prefix;
    const bool prefix_read=read_campaign_prefix(memory,image,prefix);
    session().btrace.record(BStage::resume,BStatus::entered,"native_load_game_enter",0,
        {{"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"},{"root_equal",self==root},{"request_present",request!=0}},request);
    if (!prefix_read || prefix!="GAME-") {
        session().btrace.record(BStage::resume,BStatus::refused,"base_campaign_required",0,
            {{"prefix_read",prefix_read},{"prefix_equal",prefix=="GAME-"}},request);
        session().campaign_run.refuse("base_campaign_required",BStage::resume); return;
    }
    if (self!=root) { session().campaign_run.refuse("native_load_root_mismatch",BStage::resume); return; }
    std::string destination;
    uint32_t stage_id=0,variant=2;
    auto& campaign=session().campaign_run;
    const auto snapshot=campaign.snapshot();
    if (!read(request,0x98,variant)) { campaign.refuse("native_mission_request_unreadable",BStage::resume); return; }
    const auto target=load_target(variant,death_reload,snapshot);
    if (target.action==campaign_menu::ContinueAction::wait || target.action==campaign_menu::ContinueAction::choose_mission) {
        continue_waiting.store(true); return;
    }
    continue_waiting.store(false);
    if (!select_load_request(target,request,destination,stage_id) || !read(request,0x98,variant)) {
        campaign.refuse("native_mission_request_not_selected",BStage::resume); return;
    }
    if (snapshot.restart_pending && stage_id==snapshot.restart_stage_id && !campaign.begin_restart()) return;
    if (!campaign.begin_resume(destination,stage_id,variant)) return;
    set_difficulty();
    session().btrace.record(BStage::resume,BStatus::entered,"native_load_game_call",0,{{"root_equal",true}},request);
    original_load(self,request);
    session().btrace.record(BStage::resume,BStatus::succeeded,"native_load_game_returned",0,
        {{"session_state",session().state()},{"session_fault",session().fault()}},request);
}
uint64_t set_cvar(uintptr_t self,const char* value,uint8_t force) {
    uintptr_t target=0,actual=0;
    if (self==image+0x45f8590 || (read(image+0x45f8590,0,target) && target && read(self,0,actual) && target==actual)) {
        char bytes[2]{};
        const bool valid=value && !memory.copy(reinterpret_cast<uintptr_t>(value),bytes,2).reason &&
            bytes[0]>='0' && bytes[0]<='3' && !bytes[1];
        if (!session().campaign_run.allow_difficulty(valid ? static_cast<uint32_t>(bytes[0]-'0') : 4)) return 0;
    }
    return original_cvar(self,value,force);
}
ReleaseSaveReference parser_release=nullptr;
struct SpawnFunctor { const uintptr_t* table; uintptr_t prepared; SpawnSerialize serialize; };
void invoke_spawn(SpawnFunctor* self,uintptr_t archive) { self->serialize(self->prepared,archive); }
bool valid_spawn(SpawnFunctor* self) { return self->prepared && self->serialize; }
uintptr_t campaign_serializer() {
    uintptr_t map=0,table=0,serializer=0;
    if (!spawn_read || !spawn_serialize || !read(root,0x50,map) || !read(map,0,table) ||
        table!=image+0x2ab30c8 || !read(map,0xae5e0,serializer)) return 0;
    return serializer;
}
bool finish_checkpoint_spawn(uintptr_t prepared,uint32_t subtype) {
    *reinterpret_cast<uint32_t*>(prepared+0x19c0)=subtype;
    if (subtype!=6) return true;
    uint32_t difficulty=UINT32_MAX;
    return read(prepared,0x196c,difficulty) && session().campaign_run.restore_master_difficulty(difficulty);
}
bool restore_mission_spawn(uintptr_t prepared,uintptr_t request) {
    const auto checkpoint=session().campaign_run.snapshot();
    const auto serializer=campaign_serializer();
    if (!prepared || !serializer) return false;
    const auto key_text=checkpoint_spawn_key(checkpoint.native_subtype,checkpoint.map);
    NativeString key{};
    if (!read(request,0,key.vtable)) return false;
    key.data=const_cast<char*>(key_text.c_str()); key.length=static_cast<int32_t>(key_text.size());
    key.capacity_flags=0x40000000u|static_cast<uint32_t>(key_text.size()+1);
    const uintptr_t callbacks[]={0,reinterpret_cast<uintptr_t>(invoke_spawn),reinterpret_cast<uintptr_t>(valid_spawn)};
    SpawnFunctor functor{callbacks,prepared,spawn_serialize};
    // the native layer reader appends to the list; the checkpoint contains the complete active set
    if (checkpoint.native_subtype==6) *reinterpret_cast<int32_t*>(prepared+0x1950)=0;
    const bool restored=spawn_read(serializer,reinterpret_cast<uintptr_t>(&functor),reinterpret_cast<uintptr_t>(&key),2);
    std::string restored_map,checkpoint_name;
    const bool same=restored && name(prepared,0x10,restored_map) && restored_map==checkpoint.map;
    name(prepared,0x10d0,checkpoint_name);
    session().btrace.record(BStage::parser,same?BStatus::succeeded:BStatus::refused,"native_mission_checkpoint_restore",0,
        {{"restored",restored},{"map_equal",same},{"subtype",checkpoint.native_subtype},{"checkpoint_name_bytes",checkpoint_name.size()}});
    return same && finish_checkpoint_spawn(prepared,checkpoint.native_subtype);
}
bool prepare_checkpoint_request(uintptr_t request) {
    const auto checkpoint=session().campaign_run.snapshot();
    const bool master=checkpoint.native_subtype==6;
    if (!(master ? campaign_menu::checkpoint_request(request,checkpoint.stage_id) : assign_request_map(request,checkpoint.map))) {
        session().campaign_run.refuse("native_resume_request_map_failed",BStage::parser); return false;
    }
    if (!master) *reinterpret_cast<uint32_t*>(request+0x98)=2;
    return true;
}
bool restore_enemies(uint64_t result,bool metadata_only) {
    const auto campaign=session().campaign_run.snapshot();
    return !result && !metadata_only && !campaign.restart_pending && expanded::recipe_checkpoint_enabled();
}
static const char* enemy_restore_reason(uintptr_t map, uintptr_t table, uintptr_t serializer) {
    if (!map) return "map_unreadable";
    if (table != image + 0x2ab30c8) return "map_table_unreadable_or_unexpected";
    return !serializer ? "serializer_unreadable" : "enemy_archive_or_state_invalid";
}
static uint64_t restore_parsed_enemies(uint64_t result, bool metadata_only, bool mission_checkpoint) {
    if (restore_enemies(result,metadata_only)) {
        const auto checkpoint=session().campaign_run.snapshot();
        if (checkpoint.resumed && (checkpoint.native_subtype==1 || mission_checkpoint)) {
            uintptr_t map=0,table=0,serializer=0;
            if (!read(root,0x50,map) || !read(map,0,table) || table!=image+0x2ab30c8 ||
                !read(map,0xae5e0,serializer) ||
                !expanded::read_recipe_checkpoint(serializer,checkpoint.map,checkpoint.native_subtype)) {
                commands::diagnostic_trace("AP_CHECKPOINT stage=parser_enemy_restore result=failed checkpoint=%llu reason=%s map=%llx table=%llx serializer=%llx",
                    static_cast<unsigned long long>(checkpoint.checkpoint), enemy_restore_reason(map, table, serializer), static_cast<unsigned long long>(map),
                    static_cast<unsigned long long>(table), static_cast<unsigned long long>(serializer));
                session().campaign_run.refuse("native_enemy_checkpoint_invalid",BStage::parser); result=0x10;
            }
        }
    }
    return result;
}
static void observe_campaign_parser(uintptr_t caller, SaveReference* data, uintptr_t request, uintptr_t& object, bool& reference_valid, bool& metadata_only) {
    reference_valid=data && read(data->control,8,object);
    ParserObservation observation; observation.caller=caller; observation.data=object;
    observation.native_completion=observation.caller==image+0x148c1c1;
    observation.directory_read=reference_valid && name(object,0,observation.directory);
    observation.prefix_read=reference_valid && name(object,0x70,observation.prefix);
    // 14148bf80 passes its request at +0x10. Byte +0xc8 selects duration/
    // metadata hydration; only the zero branch restores difficulty and calls
    // 140672e10 to apply a gameplay load. Preserve both native consumers.
    uint8_t mode=0;
    const bool mode_read=read(request,0xb8,mode);
    metadata_only=observation.native_completion && mode_read && mode==1;
    session().btrace.record(BStage::parser,BStatus::entered,"native_parser_purpose",0,
        {{"native_completion",observation.native_completion},{"request_mode_read",mode_read},{"request_mode",mode},
         {"metadata_only",metadata_only},{"caller_rva",caller>=image?caller-image:0}},object);
    session().campaign_run.observe_parser(std::move(observation),metadata_only);
}
uint64_t parse_game_at(uintptr_t caller,SaveReference* data,uintptr_t files,uintptr_t prepared,uintptr_t request) {
    uintptr_t object = 0; bool reference_valid = false, metadata_only = false;
    observe_campaign_parser(caller, data, request, object, reference_valid, metadata_only);
    if (!reference_valid) session().btrace.record(BStage::parser,BStatus::refused,"parser_reference_unreadable",0,
        {{"reference_present",data!=nullptr},{"object_present",object!=0}},reinterpret_cast<uintptr_t>(data));
    const bool valid=reference_valid && session().campaign_run.parser_enter(object,metadata_only);
    if (!metadata_only) prior_campaign=true;
    if (!valid) {
        session().btrace.record(BStage::parser,BStatus::blocked,"parser_refusal_release_enter",0,
            {{"reference_valid",reference_valid},{"session_state",session().state()},{"session_fault",session().fault()}},object);
        parser_release(data);
        session().btrace.record(BStage::parser,BStatus::blocked,"parser_refusal_release_returned",0,{{"native_result",0x10}},object);
        return 0x10; // same parser refusal, consumed reference; no reset/create fallback
    }
    session().btrace.record(BStage::parser,BStatus::entered,"native_parser_call",0,
        {{"reference_valid",reference_valid},{"files_present",files!=0},{"prepared_present",prepared!=0},{"request_present",request!=0}},object);
    const bool mission_checkpoint=!metadata_only && session().campaign_run.restoring_mission_checkpoint();
    if (mission_checkpoint && !prepare_checkpoint_request(request)) { parser_release(data); return 0x10; }
    auto result=original_parse(data,files,prepared,request);
    if (!result && mission_checkpoint && !restore_mission_spawn(prepared,request)) {
        session().campaign_run.refuse("native_mission_checkpoint_missing",BStage::parser); result=0x10;
    }
    result = restore_parsed_enemies(result, metadata_only, mission_checkpoint);
    session().campaign_run.parser_leave(static_cast<uint32_t>(result),metadata_only); return result;
}
void new_game_entry(uintptr_t menu, uint32_t requested, uint8_t extra_life) {
    const auto lease = campaign_hooks.enter(0);
    __try {
        return new_game(menu, requested, extra_life);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

void new_internal_entry(uintptr_t menu, uint32_t difficulty, uint8_t extra_life, uint32_t policy) {
    const auto lease = campaign_hooks.enter(1);
    __try {
        return new_internal(menu, difficulty, extra_life, policy);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

void load_game_entry(uintptr_t self, uintptr_t request) {
    const auto lease = campaign_hooks.enter(2);
    __try {
        return load_game(self, request);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

uint64_t parse_game_entry(SaveReference* data, uintptr_t files, uintptr_t prepared, uintptr_t request) {
    const auto lease = campaign_hooks.enter(3);
    __try {
        return parse_game_at(reinterpret_cast<uintptr_t>(_ReturnAddress()), data, files, prepared, request);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

uint64_t set_cvar_entry(uintptr_t self, const char* value, uint8_t force) {
    const auto lease = campaign_hooks.enter(4);
    __try {
        return set_cvar(self, value, force);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

uint64_t campaign_action_entry(uintptr_t screen, uintptr_t action) {
    const auto lease = campaign_hooks.enter(5);
    __try {
        return campaign_action(screen, action);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

void campaign_pump_entry(uintptr_t screen) {
    const auto lease = campaign_hooks.enter(6);
    __try {
        return campaign_pump(screen);
    } __finally {
        campaign_hooks.leave(lease);
    }
}

void devmenu_command_entry(uintptr_t arguments) {
    const auto lease = campaign_hooks.enter(7);
    __try {
        return devmenu_command(arguments);
    } __finally {
        campaign_hooks.leave(lease);
    }
}
}
bool admit_stage_descriptor(uintptr_t descriptor,const std::string& map,uint32_t& subtype,uint32_t& stage_id) {
    if (!read(descriptor,0x19c0,subtype) || (subtype!=1 && subtype!=2 && subtype!=6)) {
        session().campaign_run.refuse("native_checkpoint_subtype_unsupported",BStage::transition); return false;
    }
    stage_id=campaign_menu::descriptor_stage(descriptor,map,subtype);
    if (subtype==6 && !stage_id) {
        session().campaign_run.refuse("native_master_descriptor_mismatch",BStage::transition); return false;
    }
    return true;
}
static bool read_campaign_descriptor(uintptr_t self, uintptr_t descriptor, std::string& map, uint8_t& flags) {
    const bool flags_read=self==root && read(descriptor,0x1960,flags);
    const bool map_read=flags_read && name(descriptor,0x10,map);
    if (self!=root || !flags_read || !map_read) {
        session().btrace.record(BStage::transition,BStatus::refused,"native_map_descriptor_unreadable",0,
            {{"root_equal",self==root},{"flags_read",flags_read},{"flags",flags},{"map_read",map_read},{"map_bytes",map.size()}},descriptor);
        session().campaign_run.refuse("native_map_descriptor_unreadable",BStage::transition); return false;
    }
    return true;
}
static bool matching_master_layers(uintptr_t descriptor,uintptr_t declaration,uint32_t& count) {
    uintptr_t active_data=0,declared_data=0;
    uint32_t declared_count=0;
    uintptr_t active[64],declared[64];
    if (!read(descriptor,0x1950,count) || !count || count>std::size(active) ||
        !read(declaration,0xd8,declared_count) || declared_count!=count ||
        !read(descriptor,0x1948,active_data) || !read(declaration,0xd0,declared_data)) return false;
    const auto bytes=count*sizeof(uintptr_t);
    return !memory.copy(active_data,active,bytes).reason && !memory.copy(declared_data,declared,bytes).reason &&
        std::memcmp(active,declared,bytes)==0;
}
// fortress mission select submits master levels as plain missions
static void promote_fortress_master_descriptor(uintptr_t descriptor,const std::string& map) {
    uint32_t stage_id=0,subtype=0,count=0,campaign_type=0;
    uintptr_t mapload=0,declaration=0,ai_pool=0,campaign=0;
    if (!session().campaign_run.fortress_mission_pending(stage_id)) return;
    if (!read(descriptor,0x19c0,subtype) || subtype!=2 || !read(descriptor,0x19d8,mapload) || mapload) return;
    if (!campaign_menu::master_descriptor_declaration(stage_id,map,declaration) ||
        !matching_master_layers(descriptor,declaration,count)) return;
    if (!read(declaration,0xf8,ai_pool) || !read(descriptor,0x19d0,campaign) ||
        (campaign && !read(campaign,0x94,campaign_type))) return;
    *reinterpret_cast<uint32_t*>(descriptor+0x19c0)=6;
    *reinterpret_cast<uintptr_t*>(descriptor+0x19d8)=declaration;
    *reinterpret_cast<uintptr_t*>(descriptor+0x19e0)=ai_pool;
    if (campaign_type==3) *reinterpret_cast<uint32_t*>(descriptor+0x19c4)=5;
    session().btrace.record(BStage::transition,BStatus::succeeded,"fortress_master_descriptor_promoted",0,
        {{"stage_id",stage_id},{"layers",count}},descriptor);
}
bool campaign_change_begin(uintptr_t self,uintptr_t descriptor,CampaignTransition& transition) {
    if (!session().campaign_run.enabled()) return true;
    session().btrace.record(BStage::transition,BStatus::entered,"native_transition_enter",0,
        {{"event_id",transition.event_id},{"observed",transition.observed},{"depth",transition.depth},
         {"generation_before",transition.generation_before},{"root_equal",self==root}},descriptor);
    if (session().campaign_run.snapshot().phase=="armed") {
        session().btrace.record(BStage::transition,BStatus::entered,"native_startup_transition_call",0,
            {{"event_id",transition.event_id},{"depth",transition.depth}},descriptor); return true;
    } // native menu startup is observed below
    if (!transition.observed) {
        session().btrace.record(BStage::transition,BStatus::refused,"native_transition_not_observed",0,
            {{"event_id",transition.event_id},{"observed",false},{"depth",transition.depth}},descriptor);
        session().campaign_run.refuse("native_transition_not_observed",BStage::transition); return false;
    }
    if (transition.depth>1) {
        session().btrace.record(BStage::transition,BStatus::entered,"native_nested_transition_call",0,
            {{"event_id",transition.event_id},{"depth",transition.depth}},descriptor); return true;
    } // outer native operation owns the campaign result
    std::string map; uint8_t flags=0;
    if (!read_campaign_descriptor(self, descriptor, map, flags)) return false;
    // ExecuteMapChange 140666aa0 takes its menu path with bit4 and computes final
    // state0 from it (gameplay state2 otherwise). It needs no campaign parser.
    if (flags & 0x10) {
        const bool accepted=session().campaign_run.menu_begin();
        if (accepted) session().btrace.record(BStage::transition,BStatus::entered,"native_menu_transition_call",0,
            {{"event_id",transition.event_id},{"generation_before",transition.generation_before},{"flags",flags}},descriptor);
        return accepted;
    }
    const auto campaign=session().campaign_run.snapshot();
    if (!campaign.resumed && campaign.phase=="native_start_queued" && map!="game/hub/hub") {
        session().campaign_run.refuse("native_bootstrap_source_unexpected",BStage::transition); return false;
    }
    promote_fortress_master_descriptor(descriptor,map);
    uint32_t subtype=0,stage_id=0;
    if (!admit_stage_descriptor(descriptor,map,subtype,stage_id)) return false;
    transition.campaign=session().campaign_run.map_begin(map,transition.generation_before,transition.event_id,subtype,stage_id);
    const auto& namespace_id=session().namespace_id();
    fast_travel::entry_policy().bind(namespace_id.c_str(),map.c_str(),transition.generation_before,transition.campaign);
    if (transition.campaign) session().btrace.record(BStage::transition,BStatus::entered,"native_gameplay_transition_call",0,
        {{"event_id",transition.event_id},{"generation_before",transition.generation_before},{"flags",flags}},descriptor);
    return transition.campaign;
}
namespace {
void map_facts(CampaignTransition& result) {
    uintptr_t map=0; int32_t difficulty=-1; std::string actual;
    result.map_read=read(root,0x50,map) && map && name(map,0x9a060,actual) && actual.size()<result.map.size();
    if (result.map_read) std::memcpy(result.map.data(),actual.c_str(),actual.size()+1);
    result.difficulty_read=map && effective_difficulty(map,difficulty);
    result.difficulty=static_cast<uint32_t>(difficulty);
}
}
void campaign_change_end(CampaignTransition& transition) {
    if (!session().campaign_run.enabled()) return;
    if (!transition.campaign) {
        session().btrace.record(BStage::transition,transition.abnormal?BStatus::refused:BStatus::succeeded,
            transition.abnormal?"native_noncampaign_transition_abnormal":"native_noncampaign_transition_returned",0,
            {{"event_id",transition.event_id},{"depth",transition.depth},{"native_return",transition.native_return},
             {"state_read",transition.state_read},{"game",transition.game},{"generation_after",transition.generation_after},{"abnormal",transition.abnormal}});
        if (transition.depth==1) prior_campaign|=!transition.native_return || (transition.state_read && transition.game==SC_GAME_IN_GAME);
        return;
    }
    prior_campaign=true; map_facts(transition);
    session().campaign_run.map_end(transition);
    const auto observed=session().campaign_run.snapshot();
    if (observed.map_active) campaign_menu::menu().loaded(observed.map.c_str(),observed.stage_id);
}
static void campaign_checkpoint_boundary(CampaignTransition transition,bool full_checkpoint) {
    if (!session().campaign_run.enabled()) return;
    transition.state_read=read(root,0x44,transition.game); map_facts(transition);
    const auto campaign=session().campaign_run.snapshot();
    const auto stage=campaign.native_subtype!=6 || full_checkpoint ? campaign_menu::room_checkpoint_stage(campaign) : 0;
    const auto ready=session().campaign_run.checkpoint_ready(transition,stage);
    commands::diagnostic_trace("AP_CHECKPOINT stage=checkpoint_trigger ready=%d generation=%llu state_read=%d map_read=%d difficulty_read=%d",
        ready, static_cast<unsigned long long>(transition.generation_after), transition.state_read, transition.map_read, transition.difficulty_read);
}
namespace {
bool owned_campaign_slot(const CampaignSnapshot& campaign) {
    ProfileChoice choice{};
    return campaign.enabled && session().accepts_requests() && session().profile_choice(choice) &&
        choice.index==0 && campaign.slot==choice.name.data();
}
bool active_stage(uintptr_t map,const CampaignSnapshot& campaign) {
    uintptr_t current=0; uint32_t game=0;
    if (!read(root,0x44,game) || game!=SC_GAME_IN_GAME || !read(root,0x50,current) || current!=map) return false;
    std::string actual;
    uint32_t subtype=0;
    return name(map,0x9a060,actual) && actual==campaign.map && read(map,0x19c8,subtype) &&
        subtype==campaign.native_subtype && campaign.stage_id && campaign_menu::descriptor_stage(map+8,actual,subtype)==campaign.stage_id;
}
bool room_master(const CampaignSnapshot& campaign) {
    return campaign.native_subtype==6 && campaign_menu::room_checkpoint_stage(campaign)==campaign.stage_id;
}
bool owned_active_stage(uintptr_t map,const CampaignSnapshot& campaign) {
    return owned_campaign_slot(campaign) && active_stage(map,campaign);
}
bool selected_master(uintptr_t destination,const CampaignSnapshot& campaign) {
    std::string map;
    if (!campaign.menu_stage_id || !name(destination,0x10,map)) return false;
    return campaign_menu::room_master_stage(campaign.menu_stage_id,map);
}
bool is_master_map(uintptr_t map) {
    uint32_t subtype=0;
    return read(map,0x19c8,subtype) && subtype==6;
}
bool request_slot_matches(uintptr_t request,const CampaignSnapshot& campaign) {
    std::string slot;
    return name(request,0,slot) && slot==campaign.slot;
}
bool master_save_slot(uintptr_t map,uintptr_t native_slot,const CampaignSnapshot& campaign) {
    return owned_active_stage(map,campaign) && room_master(campaign) && request_slot_matches(native_slot,campaign);
}
bool queued_slot_matches(uintptr_t name,const CampaignSnapshot& campaign) {
    char slot[32]{};
    if (campaign.slot.empty() || campaign.slot.size()>=sizeof(slot)) return false;
    const auto size=campaign.slot.size()+1;
    return !memory.copy(name,slot,size).reason && !std::memcmp(slot,campaign.slot.c_str(),size);
}
uint8_t queued_stage_tag(uint32_t stage) {
    const auto route=campaign_menu::stage_route(stage);
    return route && route->index<127 ? static_cast<uint8_t>((route->index+1)<<1) : 0;
}
bool full_save_request(uintptr_t request) {
    return *reinterpret_cast<const uint8_t*>(request+0x64)!=0 &&
        !*reinterpret_cast<const uint8_t*>(request+0x66) && !*reinterpret_cast<const uint8_t*>(request+0x6a);
}
void set_queued_persistence(uintptr_t map,uintptr_t name,bool requested) {
    // the queue copies +0x69 verbatim until dispatch replaces it with a subtype flag
    auto& tag=*reinterpret_cast<uint8_t*>(map+0x1a91);
    tag&=1;
    uint8_t stored=0;
    if (!is_master_map(map) || !read(map,0x1a89,stored)) return;
    const auto campaign=session().campaign_run.snapshot();
    const auto request=map+0x1a28;
    const auto stage_tag=queued_stage_tag(campaign.stage_id);
    const bool keep=requested && !stored && stage_tag && full_save_request(request) &&
        master_save_slot(map,request,campaign) && queued_slot_matches(name,campaign);
    if (keep) {
        tag|=stage_tag;
        *reinterpret_cast<uint8_t*>(request+0x61)=1;
    }
    session().btrace.record(BStage::queued_persist,BStatus::succeeded,keep ? "kept" : "vanilla",campaign.checkpoint,
        {{"stage",campaign.stage_id},{"requested",requested}});
}
using QueueCheckpoint=uint64_t(*)(uintptr_t,uintptr_t,uint8_t,uint8_t,uint8_t,uint8_t);
uint64_t queue_checkpoint_entry(uintptr_t map,uintptr_t name,uint8_t persist,uint8_t start,uint8_t checkpoint,uint8_t flags) {
    const auto lease=campaign_hooks.enter(10);
    __try {
        const auto result=reinterpret_cast<QueueCheckpoint>(lease.original)(map,name,persist,start,checkpoint,flags);
        if (lease.committed && (result&0xff)) set_queued_persistence(map,name,persist!=0);
        return result;
    } __finally { campaign_hooks.leave(lease); }
}
bool dispatched_master(uint8_t tag,uintptr_t map,uintptr_t request) {
    if (!tag || !full_save_request(request)) return false;
    const auto campaign=session().campaign_run.snapshot();
    return tag==queued_stage_tag(campaign.stage_id) && master_save_slot(map,request,campaign);
}
int dispatch_inhibition(uintptr_t map,int cvar) {
    if (!cvar) return *reinterpret_cast<const uint8_t*>(map+0x19d0);
    uint8_t inhibited=0;
    return read(map,0x19d0,inhibited) ? inhibited : -1;
}
uint8_t dispatched_persist(uint32_t subtype,uintptr_t request,uint8_t tag,bool committed) {
    const auto setting=*reinterpret_cast<const uintptr_t*>(image+0x45f5d80);
    const auto cvar=*reinterpret_cast<const int32_t*>(setting+8);
    const auto map=*reinterpret_cast<const uintptr_t*>(image+0x45f7370);
    const auto inhibited=dispatch_inhibition(map,cvar);
    const bool gate=cvar || inhibited==0;
    const auto pre=*reinterpret_cast<const uint8_t*>(request+0x61);
    const bool native=gate && subtype!=6;
    if (!committed) return native;
    const bool keep=gate && subtype==6 && pre==1 && dispatched_master(tag & 0xfe,map,request);
    const bool post=native || keep;
    session().btrace.record(BStage::dispatched_persist,BStatus::succeeded,keep ? "kept" : "vanilla",0,
        {{"pre",pre},{"post",post},{"subtype",subtype},{"cvar",cvar},{"inhibited",inhibited}},request);
    return post;
}
bool next_map_persist(uintptr_t map) {
    uintptr_t setting=0;
    int32_t mode=0;
    uint8_t inhibited=0;
    if (!read(image+0x45f5d80,0,setting) || !read(setting,8,mode) || !read(map,0x19d0,inhibited)) return false;
    return mode!=0 || !inhibited;
}
void set_transition_persistence(uintptr_t job_request) {
    uintptr_t destination=0,map=0;
    uint32_t supplied=0;
    // the first NextMap job copy keeps its destination descriptor immediately before the request
    if (!read(job_request-sizeof(uintptr_t),0,destination) || !read(destination,0x19c0,supplied) || supplied!=6) return;
    read(image+0x45f7370,0,map);
    const auto campaign=session().campaign_run.snapshot();
    const bool owned=owned_active_stage(map,campaign) && request_slot_matches(job_request,campaign);
    const bool keep=owned && (room_master(campaign) || selected_master(destination,campaign)) && next_map_persist(map);
    if (keep) *reinterpret_cast<uint8_t*>(job_request+0x61)=1;
    session().btrace.record(BStage::next_map_persist,BStatus::succeeded,keep ? "kept" : "vanilla",campaign.checkpoint,
        {{"stage",campaign.stage_id},{"selected_stage",campaign.menu_stage_id}});
}
using CopySaveRequest=uintptr_t(*)(uintptr_t,uintptr_t);
uintptr_t copy_save_request_entry(uintptr_t destination,uintptr_t source) {
    const auto lease=campaign_hooks.enter(8);
    __try {
        const auto result=reinterpret_cast<CopySaveRequest>(lease.original)(destination,source);
        if (lease.committed && reinterpret_cast<uintptr_t>(_ReturnAddress())==image+0x66df89)
            set_transition_persistence(destination);
        return result;
    } __finally { campaign_hooks.leave(lease); }
}
struct ImportedRecords {
    std::array<BFact,5> sizes{{
        {"playerGameData_0_1_2",-1},{"playerCheckpointData_0_2_2",-1},{"inventoryGameData_0_1_2",-1},
        {"inventoryCheckpointData_0_2_2",-1},{"inventoryAmmoCount_0_2_2",-1}}};
};
using EncodedSize=int32_t(*)(uintptr_t);
EncodedSize encoded_size=nullptr;
void record_import_size(uintptr_t record,ImportedRecords& records) {
    const auto& key=*reinterpret_cast<const NativeString*>(record);
    if (key.length<1 || key.length>40 || !key.data) return;
    const std::string_view name(key.data,static_cast<size_t>(key.length));
    for (auto& fact:records.sizes) {
        if (name!=fact.key) continue;
        const auto data=*reinterpret_cast<const uint8_t*>(record+0x30) ?
            *reinterpret_cast<const uintptr_t*>(record+0x38) : record+0x31;
        fact.value=encoded_size(data);
        break;
    }
}
void imported_sizes(uintptr_t serializer,uint64_t result,ImportedRecords& records) {
    int32_t count=0;
    // the disabled importer returns its cvar pointer with al cleared and leaves the previous table intact
    if (result>1 || !read(serializer,0x114018,count) || count<0 || count>0x1800) return;
    for (int32_t i=0;i<count;++i) record_import_size(serializer+0x78018+i*0x68,records);
}
using ImportStream=uint64_t(*)(uintptr_t,uintptr_t);
BStage import_caller(uintptr_t rva) {
    switch (rva) {
        case 0x69a04f: return BStage::parser_stream;
        case 0x661df0: return BStage::map_create_stream;
        case 0x6d30bd: return BStage::map_load_stream;
        default: return BStage::count;
    }
}
const char* import_source(BStage path,uintptr_t stream) {
    if (path==BStage::parser_stream) return "incoming";
    uintptr_t files=0,retained=0;
    if (!read(root,0x88,files) || (files && !read(files,0,retained))) return "unreadable";
    return stream==retained ? "retained" : "incoming";
}
void trace_import(BStage path,uintptr_t stream,uint64_t result,const ImportedRecords& records) {
    const auto campaign=session().campaign_run.snapshot();
    session().btrace.record_fields(path,(result&0xff) ? BStatus::succeeded : BStatus::pending,
        import_source(path,stream),campaign.checkpoint,records.sizes.data(),records.sizes.size(),stream);
}
uint64_t import_stream_entry(uintptr_t serializer,uintptr_t stream) {
    const auto lease=campaign_hooks.enter(9);
    __try {
        const auto result=reinterpret_cast<ImportStream>(lease.original)(serializer,stream);
        const auto path=import_caller(reinterpret_cast<uintptr_t>(_ReturnAddress())-image);
        if (lease.committed && path!=BStage::count) {
            ImportedRecords records{};
            imported_sizes(serializer,result,records);
            trace_import(path,stream,result,records);
        }
        return result;
    } __finally { campaign_hooks.leave(lease); }
}
bool provider_master_checkpoint(SaveFuture** out,SaveReference* data) {
    const auto reference=reinterpret_cast<uintptr_t>(data);
    uintptr_t job=0,request=0;
    // this provider call passes rsp+38 as its reference and keeps the job at rsp+30
    if (reinterpret_cast<uintptr_t>(out)!=reference+0x20 || !read(reference-8,0,job) || !read(job,8,request)) return false;
    uint8_t checkpoint=0,reuse_stream=0,slot_details=0;
    return read(request,0x64,checkpoint) && checkpoint && read(request,0x66,reuse_stream) && !reuse_stream &&
        read(request,0x6a,slot_details) && !slot_details;
}
bool factory_persist_eligible(uintptr_t request,bool leaving) {
    // both callers keep the sampled mode, inhibition and cvar below the stack request
    const auto fields=request-(leaving ? 0x3d0 : 0x50);
    uint8_t mode_five=0,inhibited=0,argument=0;
    int32_t cvar=0;
    if (!read(fields,0,mode_five) || !read(fields,1,inhibited) ||
        !read(fields,leaving ? 8 : 0x28,cvar) || !read(request,0x63,argument)) return false;
    return (!mode_five || argument) && (cvar || !inhibited);
}
void check_factory_persistence(uintptr_t caller,uintptr_t request) {
    const auto rva=caller-image;
    if (rva!=0x674744 && rva!=0x674bac) return;
    uintptr_t map=0;
    if (!read(image+0x45f7370,0,map) || !is_master_map(map)) return;
    const auto campaign=session().campaign_run.snapshot();
    const bool leaving=rva==0x674bac;
    const bool keep=master_save_slot(map,request,campaign) && factory_persist_eligible(request,leaving);
    if (keep) *reinterpret_cast<uint8_t*>(request+0x61)=1;
    session().btrace.record(leaving ? BStage::leave_persist : BStage::save_game_persist,
        BStatus::succeeded,keep ? "kept" : "vanilla",campaign.checkpoint,{{"stage",campaign.stage_id}});
}
}
extern "C" uint8_t sc_dispatched_persist(uint32_t subtype,uintptr_t request,uint8_t tag) {
    const auto lease=campaign_hooks.enter(11);
    __try { return dispatched_persist(subtype,request,tag,lease.committed); }
    __finally { campaign_hooks.leave(lease); }
}
SaveReference* campaign_save_factory(uintptr_t caller,uintptr_t expected_caller,uintptr_t manager,
        SaveReference* out,uint32_t user,uintptr_t request,NativeSaveFactory original) {
    if (session().campaign_run.enabled()) session().btrace.record(BStage::checkpoint_factory,BStatus::entered,"native_campaign_factory_enter",0,
        {{"caller_equal",caller==expected_caller},{"out_present",out!=nullptr},{"request_present",request!=0},{"manager_present",manager!=0}},request);
    if (session().campaign_run.enabled()) check_factory_persistence(caller,request);
    if (caller==expected_caller) campaign_checkpoint_boundary(native::checkpoint_transition(),false);
    const auto result=native_save_factory(session().native_writes,caller,expected_caller,manager,out,user,request,original);
    if (session().campaign_run.enabled()) session().btrace.record(BStage::checkpoint_factory,BStatus::succeeded,"native_campaign_factory_returned",0,
        {{"caller_equal",caller==expected_caller},{"result_present",result!=nullptr},{"result_out_equal",result==out}},reinterpret_cast<uintptr_t>(out));
    return result;
}
SaveFuture** campaign_write_provider(uintptr_t caller, engine::Memory& source_memory, uintptr_t provider,
        SaveFuture** out, uintptr_t identity, SaveReference* data, const WriteCalls& calls) {
    // both native save modes pass their serialized SaveData reference to this provider call
    const bool checkpoint = caller == calls.image_base + 0x14897c3;
    if (session().campaign_run.enabled()) session().btrace.record(BStage::checkpoint_factory,BStatus::entered,"campaign_provider_continuation_enter",0,
        {{"caller_equal",checkpoint},{"reference_present",data!=nullptr},{"provider_present",provider!=0},{"out_present",out!=nullptr}},reinterpret_cast<uintptr_t>(data));
    if (checkpoint) campaign_checkpoint_boundary(native::checkpoint_transition(),provider_master_checkpoint(out,data));
    const auto result=write_scoped(session(), source_memory, provider, out, identity, data, calls, checkpoint);
    if (session().campaign_run.enabled()) session().btrace.record(BStage::checkpoint_factory,BStatus::succeeded,"campaign_provider_continuation_returned",0,
        {{"caller_equal",checkpoint},{"result_present",result!=nullptr},{"result_out_equal",result==out},
         {"session_state",session().state()},{"session_fault",session().fault()}},reinterpret_cast<uintptr_t>(data));
    return result;
}
bool restart_checkpoint_reload() {
    if (!session().campaign_run.snapshot().restart_pending) return false;
    const auto request=campaign_menu::restart_load_request();
    if (!request) session().campaign_run.restart_failed("restart_mission_entry_unavailable");
    else {
        uintptr_t map=0,info=0;
        if (!read(root,0x50,map) || !read(map,0x19d8,info) || !info)
            session().campaign_run.restart_failed("restart_campaign_info_unavailable");
        else {
            *reinterpret_cast<uintptr_t*>(request+0xa0)=info;
            load_game(root,request,true);
        }
    }
    return true;
}
std::array<native::Target,14> campaign_targets(uintptr_t base) {
    const auto& rvas = builds::steam_20260818().campaign_save_rvas;
    const auto& bytes = builds::steam_20260818().campaign_save_bytes;
    std::array<native::Target,14> targets{};
    for (unsigned i=0;i<targets.size();++i) {
        targets[i].address=base+rvas[i];
        if (std::strlen(bytes[i])!=64) return {};
        const auto digit=[](char c){return c<='9'?c-'0':c-'a'+10;};
        for (size_t n=0;n<32;++n) targets[i].bytes[n]=static_cast<uint8_t>(digit(bytes[i][2*n])*16+digit(bytes[i][2*n+1]));
        if (i==0) {
            constexpr const char* signature="008bda4c8d0dced86e01ba8a000000488d4de041b809000000e8926df0fec685";
            targets[i].signature_offset=64;
            for (size_t n=0;n<32;++n) targets[i].signature[n]=static_cast<uint8_t>(digit(signature[2*n])*16+digit(signature[2*n+1]));
        }
    }
    return targets;
}
static bool validate_dispatch(const engine::Image& executable,HANDLE stop) {
    auto target=native::target_from_hex(image+0x66add0,"4883ec4848895c245848896c246048897c2438488bf94c89642430488d0dd6f8");
    const struct { uint32_t offset; const char* bytes; } windows[]={
        {0x199,"4c8bb7a09c00008b88c01900004c89a7989d00008d41fea9fbffffff0f95c041"},
        {0x1b8,"41884669488b05edadf803443960087510488b05d0c3f8034438a0d019000075"},
        {0x1d0,"4438a0d0190000750a83f90674050fb6c3eb0232c0ba18000000418846614c8d"}};
    for (const auto& window:windows) {
        target.signature_offset=window.offset;
        target.signature=native::target_from_hex(0,window.bytes).bytes;
        if (native::validate_recorded(session().installation,memory,executable,target,stop,GetTickCount64()+3000,4,20)) return false;
    }
    return true;
}
bool install_campaign_hooks(const engine::Binding& binding,HANDLE stop) {
    if (!session().campaign_requested()) return true;
    image=binding.image.base; root=binding.root;
    const auto targets=campaign_targets(image);
    for (unsigned i=0;i<targets.size();++i)
        if (native::validate_recorded(session().installation,memory,binding.image,targets[i],stop,GetTickCount64()+3000,4,i)) return false;
    const native::Target master_targets[]={
        native::target_from_hex(image+0x65b070,"48895c2408574883ec20488bda488bf9e85becd9ff488d5330488d4f30e84eec"),
        native::target_from_hex(image+0x55cb80,"405641564883ec78488b05491ec5034833c44889442450488b0512b308044c8b"),
        native::target_from_hex(image+0x6a36e0,"48895c2420565741564883ec4080b914e60a0000488bf2410fb6d9488bf9450f"),
        native::target_from_hex(image+0x559ac0,"48895c241048896c24185657415441554157b830200000e8c4223102482be048")};
    constexpr unsigned master_ids[]={15,16,18,19};
    for (unsigned i=0;i<std::size(master_targets);++i)
        if (native::validate_recorded(session().installation,memory,binding.image,master_targets[i],stop,GetTickCount64()+3000,4,master_ids[i])) return false;
    if (!validate_dispatch(binding.image,stop)) return false;
    void* detours[] = {reinterpret_cast<void*>(new_game_entry),      reinterpret_cast<void*>(new_internal_entry),
                       reinterpret_cast<void*>(load_game_entry),     reinterpret_cast<void*>(parse_game_entry),
                       reinterpret_cast<void*>(set_cvar_entry),      reinterpret_cast<void*>(campaign_action_entry),
                       reinterpret_cast<void*>(campaign_pump_entry), reinterpret_cast<void*>(devmenu_command_entry)};
    constexpr unsigned hooked[]={0,1,2,3,4,5,10,11};
    hooks::HookSpec specs[std::size(campaign_originals)]{};
    for (unsigned i = 0; i < 8; ++i)
        specs[i] = {targets[hooked[i]].address, detours[i], &campaign_originals[i], hooked[i],
                    static_cast<uint32_t>(targets[hooked[i]].address - image)};
    void* master_detours[]={reinterpret_cast<void*>(copy_save_request_entry),reinterpret_cast<void*>(import_stream_entry),
        reinterpret_cast<void*>(queue_checkpoint_entry)};
    for (unsigned i=0;i<std::size(master_detours);++i)
        specs[8+i]={master_targets[i].address,master_detours[i],&campaign_originals[8+i],master_ids[i],
            static_cast<uint32_t>(master_targets[i].address-image)};
    sc_dispatch_store=image+0x66afb5;
    specs[11]={image+dispatch_rva,reinterpret_cast<void*>(sc_dispatch_checkpoint),&campaign_originals[11],20,dispatch_rva};
    original_new = HookOriginal<campaign_hooks, 0, NewGame>::call;
    original_internal = HookOriginal<campaign_hooks, 1, NewInternal>::call;
    original_load = HookOriginal<campaign_hooks, 2, LoadGame>::call;
    original_parse = HookOriginal<campaign_hooks, 3, ParseGame>::call;
    original_cvar = HookOriginal<campaign_hooks, 4, SetCvar>::call;
    original_action = HookOriginal<campaign_hooks, 5, CampaignAction>::call;
    original_pump = HookOriginal<campaign_hooks, 6, CampaignPump>::call;
    original_devmenu = HookOriginal<campaign_hooks, 7, CampaignDevMenu>::call;
    parser_release=reinterpret_cast<ReleaseSaveReference>(image+0x367770);
    set_integer=reinterpret_cast<SetInteger>(targets[6].address); selected_slot=reinterpret_cast<SelectedSlot>(targets[7].address);
    select_slot=reinterpret_cast<SelectSlot>(targets[8].address); main_menu=reinterpret_cast<Menu>(targets[9].address);
    spawn_read=reinterpret_cast<SpawnRead>(targets[12].address); spawn_serialize=reinterpret_cast<SpawnSerialize>(targets[13].address);
    encoded_size=reinterpret_cast<EncodedSize>(master_targets[3].address);
    return campaign_hooks.install(specs, stop);
}
#ifdef SC_NATIVE_TESTING
void test_campaign_spawn(SpawnRead reader,SpawnSerialize serializer,bool(*assign)(uintptr_t,const std::string&)) {
    spawn_read=reader; spawn_serialize=serializer; assign_request_map=assign;
}
uint64_t test_campaign_parse_prepared(uintptr_t caller,SaveReference* data,uintptr_t prepared,uintptr_t request) {
    return parse_game_at(caller,data,0,prepared,request);
}
void test_campaign_binding(uintptr_t base, uintptr_t object) { image=base; root=object; prior_campaign=false; }
void test_campaign_calls(const CampaignNativeTestCalls& calls) {
    original_new=calls.new_game; original_internal=calls.internal; original_action=calls.action;
    selected_slot=calls.slot; select_slot=calls.select; main_menu=calls.menu; set_integer=calls.integer; original_cvar=calls.cvar;
    original_pump=calls.pump;
    original_devmenu=calls.devmenu;
}
void test_campaign_devmenu(uintptr_t arguments) { devmenu_command(arguments); }
void test_campaign_pump(uintptr_t screen) { campaign_pump(screen); }
uint64_t test_campaign_action(uintptr_t screen,uintptr_t action) { return campaign_action(screen,action); }
void test_campaign_internal(uintptr_t menu,uint32_t difficulty,uint8_t extra,uint32_t policy) { new_internal(menu,difficulty,extra,policy); }
void test_campaign_new(uintptr_t menu,uint32_t difficulty,uint8_t extra) { new_game(menu,difficulty,extra); }
uint64_t test_campaign_cvar(uintptr_t object,const char* value,uint8_t force) { return set_cvar(object,value,force); }
void test_campaign_parser(uint64_t(*parse)(SaveReference*,uintptr_t,uintptr_t,uintptr_t),ReleaseSaveReference release) {
    original_parse=parse; parser_release=release;
}
uint64_t test_campaign_parse(uintptr_t caller,SaveReference* data,uintptr_t request) {
    return parse_game_at(caller,data,1,1,request);
}
#endif
}
