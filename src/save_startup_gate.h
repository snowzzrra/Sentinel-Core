// Copyright (c) 2026 snowzzrra. MIT; see ../LICENSE.
#pragma once
#include "save_b_trace.h"
#include "sentinel_engine.h"
#include <atomic>

namespace sentinel::save {
// One process-lifetime gate. Arm before publishing the RootInit detour; never
// reset/close its event while a retained native entry can still reach it.
class StartupGate final {
public:
    enum class State : uint32_t { unarmed, pending, ready, failed, cancelled, wait_failed, missed, mismatch, replay };
    struct Result { State state; uint32_t error=0; };
    struct Arm {
        uint64_t at_ms=0;
        uint32_t manager_read_reason=SC_REASON_NOT_SAMPLED,root_read_reason=SC_REASON_NOT_SAMPLED,
            vtable_read_reason=SC_REASON_NOT_SAMPLED,init_read_reason=SC_REASON_NOT_SAMPLED;
        bool manager_present=false,root_equals_binding=false,init_equals_target=false;
    };
    StartupGate()=default;
    StartupGate(const StartupGate&)=delete;
    StartupGate& operator=(const StartupGate&)=delete;
    ~StartupGate() {
        if (proof_) CloseHandle(proof_);
        if (event_) CloseHandle(event_);
    }
    bool arm(DWORD budget = INFINITE) {
        begin_ms_ = GetTickCount64();
        if (budget != INFINITE) {
            deadline_ = begin_ms_ + budget;
            proof_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
            if (!proof_) { state_ = State::failed; return false; }
        }
        event_ = CreateEventW(nullptr, TRUE, FALSE, nullptr);
        if (!event_) { state_ = State::failed; return false; }
        state_.store(State::pending, std::memory_order_release);
        if (cancel_requested_.load(std::memory_order_acquire)) cancel();
        return true;
    }
    bool tcp() const { return deadline_ != 0; }
    uint64_t deadline() const { return deadline_; }
    State outcome() const { return state_.load(std::memory_order_acquire); }
    bool pending() {
        if (outcome() == State::pending && tcp() && !timeout()) finish(State::missed);
        return outcome() == State::pending;
    }
    void fail(State reason = State::failed) { finish(reason); }
    bool authenticated() {
        if (!pending()) return false;
        if (!SetEvent(proof_)) { fail(); return false; }
        return released().state == State::ready;
    }
    bool await_proof(HANDLE stop) {
        if (!pending()) return false;
        HANDLE events[]{event_, stop, proof_};
        const auto result = WaitForMultipleObjects(3, events, FALSE, timeout());
        if (result == WAIT_OBJECT_0 + 2) return pending();
        if (result == WAIT_OBJECT_0 + 1) cancel();
        else if (result != WAIT_OBJECT_0) fail(result == WAIT_TIMEOUT ? State::missed : State::wait_failed);
        return false;
    }
    Result wait() {
        const auto observed = outcome();
        if (observed != State::pending) return {observed};
        uint64_t missing=0; first_wait_ms_.compare_exchange_strong(missing,GetTickCount64());
        waiting_.fetch_add(1,std::memory_order_acq_rel);
        // no session, diagnostic, installer or native lock is held here
        const auto result = released();
        waiting_.fetch_sub(1,std::memory_order_acq_rel);
        return result;
    }
    uint64_t begin_ms() const { return begin_ms_; }
    uint32_t waiting() const { return waiting_.load(std::memory_order_acquire); }
    void cancel() {
        cancel_requested_.store(true, std::memory_order_release);
        finish(State::cancelled);
    }
    void observe_arm(const Arm& value) { std::lock_guard<std::mutex> guard(observation_mutex_); arm_=value; }
    void entered(bool root_equal,bool caller_equal,uint64_t caller_rva) {
        std::lock_guard<std::mutex> guard(observation_mutex_);
        if (!entry_ms_) { entry_ms_=GetTickCount64(); entry_thread_=GetCurrentThreadId();
            root_equal_=root_equal; caller_equal_=caller_equal; caller_rva_=caller_rva; }
    }
    void record(BTrace& trace,BStatus status,const char* predicate,State state,uint32_t error=0) const {
        std::lock_guard<std::mutex> guard(observation_mutex_);
        const uint32_t reasons[]{arm_.manager_read_reason,arm_.root_read_reason,arm_.vtable_read_reason,arm_.init_read_reason};
        uint32_t read_step=0,read_reason=SC_REASON_NONE;
        for (uint32_t i=0;i<std::size(reasons);++i) if (reasons[i]) { read_step=i+1; read_reason=reasons[i]; break; }
        trace.record(BStage::startup_gate,status,predicate,0,
            {{"gate_state",state},{"install_begin_ms",begin_ms_},{"arm_ms",arm_.at_ms},
             {"install_complete_ms",complete_ms_},{"first_wait_ms",first_wait_ms_.load(std::memory_order_acquire)},
             {"startup_enter_ms",entry_ms_},{"startup_thread",entry_thread_},{"wait_error",error},
             {"arm_read_step",read_step},{"arm_read_reason",read_reason},
             {"manager_present",arm_.manager_present},{"root_equals_binding",arm_.root_equals_binding},
             {"init_slot_equals_target0",arm_.init_equals_target},{"root_equal",root_equal_},
             {"caller_equal",caller_equal_},{"caller_rva",caller_rva_}});
    }
    // scope completion covers every return and c++ exception from installation
    class Completion final {
    public:
        explicit Completion(StartupGate& gate,BTrace* trace=nullptr):gate_(gate),trace_(trace) {}
        Completion(const Completion&)=delete;
        Completion& operator=(const Completion&)=delete;
        ~Completion() {
            if (!active_) return;
            result_ = gate_.finish(result_, !gate_.tcp());
            { std::lock_guard<std::mutex> guard(gate_.observation_mutex_); gate_.complete_ms_=GetTickCount64(); }
            if (trace_) gate_.record(*trace_,result_==State::ready?BStatus::succeeded:BStatus::refused,
                result_==State::ready?"startup_gate_installation_ready":result_==State::cancelled?
                    "startup_gate_installation_cancelled":"startup_gate_installation_failed",result_);
            if (!gate_.tcp()) SetEvent(gate_.event_);
        }
        void ready() { result_=State::ready; }
        void cancel() { result_=State::cancelled; }
        void disarm() { active_=false; }
    private:
        StartupGate& gate_; BTrace* trace_; State result_=State::failed; bool active_=true;
    };
private:
    bool proven() const { return proof_ && WaitForSingleObject(proof_, 0) == WAIT_OBJECT_0; }
    // the deadline only bounds the wait for the launcher's proof; installation itself has no deadline
    DWORD timeout() const {
        if (!tcp() || proven()) return INFINITE;
        const auto now = GetTickCount64();
        return now < deadline_ ? static_cast<DWORD>(deadline_ - now) : 0;
    }
    State finish(State result, bool defer_signal = false) {
        if (tcp() && result == State::ready && WaitForSingleObject(proof_, 0) != WAIT_OBJECT_0)
            result = State::failed;
        if (tcp() && !timeout()) result = State::missed;
        auto expected = State::pending;
        if (!state_.compare_exchange_strong(expected, result, std::memory_order_acq_rel)) return expected;
        if (!defer_signal) SetEvent(event_);
        return result;
    }
    Result released() {
        auto result = WaitForSingleObject(event_, timeout());
        while (result == WAIT_TIMEOUT && proven()) result = WaitForSingleObject(event_, INFINITE);
        if (result == WAIT_OBJECT_0) return {outcome()};
        const auto error = result == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
        if (!tcp()) return {State::wait_failed, error};
        return {finish(result == WAIT_TIMEOUT ? State::missed : State::wait_failed), error};
    }
    HANDLE event_=nullptr, proof_=nullptr;
    uint64_t deadline_=0;
    std::atomic<State> state_{State::unarmed};
    std::atomic<bool> cancel_requested_{false};
    std::atomic<uint32_t> waiting_{0};
    uint64_t begin_ms_=0;
    std::atomic<uint64_t> first_wait_ms_{0};
    mutable std::mutex observation_mutex_;
    Arm arm_{}; uint64_t entry_ms_=0,complete_ms_=0,caller_rva_=0; uint32_t entry_thread_=0;
    bool root_equal_=false,caller_equal_=false;
};
extern StartupGate startup_gate;
}
