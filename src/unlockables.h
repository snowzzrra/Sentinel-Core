#pragma once
#include "engine_observer.h"
#include "sentinel_evidence.h"

namespace sentinel::unlockables {
using StatName = const char* (*)(uintptr_t, const char*, int64_t, const char*);
using Goal = int32_t (*)(uintptr_t, uint32_t);

void install(const engine::Binding&, HANDLE stop);
void observe(uintptr_t player, const sc_evidence_scope&, sc_unlockables_result&);
void finish(sc_unlockables_result&, const sc_evidence_scope&, uint64_t checkpoint);

#ifdef SC_NATIVE_TESTING
void use_fixture(const uintptr_t* registry, StatName, Goal);
#endif
}
