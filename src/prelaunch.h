#pragma once
#include "save_storage.h"
namespace sentinel::prelaunch {
struct TcpControl {
    storage::Descriptor descriptor;
    std::string run, hash, room;
};
storage::Result prepare_tcp();
const TcpControl& tcp_control();
bool control_matches();
}
