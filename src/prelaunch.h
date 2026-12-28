#pragma once
#include "save_storage.h"
namespace sentinel::prelaunch {
struct TcpControl {
    storage::Descriptor descriptor;
    std::string run, hash, room;
};
std::wstring launcher_base(bool& present, std::string& hash);
storage::Result prepare_tcp();
const TcpControl& tcp_control();
bool control_matches();
}
