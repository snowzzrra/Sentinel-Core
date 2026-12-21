#pragma once
#include "sentinel_inspection.h"
#include <windows.h>
#include "sentinel_protocol_generated.h"

namespace sentinel {
// only core's serialized explicit lifecycle calls start/stop; no dllmain work
DWORD start_inspection();
DWORD stop_inspection();
HANDLE start_observer(HANDLE stop);
namespace v2 { class Stream; }
enum class PeerAuth { none, verified };
void serve_v2_client(v2::Stream&, PeerAuth);
bool process_v2(PeerAuth, const generated::wire_header_2&, const generated::Bytes&, generated::Bytes&);
Snapshot current_snapshot();
sc_engine_snapshot current_engine_snapshot();
void publish_engine(const sc_engine_snapshot& snapshot);
sc_context_snapshot current_context_snapshot();
void publish_context(const sc_context_snapshot& snapshot);
sc_save_snapshot current_save_snapshot();
void publish_save(const sc_save_snapshot& snapshot);
void inspection_failed(DWORD error);
}
