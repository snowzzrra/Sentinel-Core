#include "inspection_server.h"
#include "inspection_tcp.h"
#include "win_io.h"

namespace sentinel {
namespace {
HANDLE stop = nullptr, observer = nullptr, worker = nullptr;
}
DWORD close_service_handles() {
    DWORD error = ERROR_SUCCESS;
    auto close = [&](HANDLE& handle) {
        if (handle && handle != INVALID_HANDLE_VALUE && !CloseHandle(handle)) { error = GetLastError(); return; }
        handle = nullptr;
    };
    close(observer);
    close(worker);
    close(stop);
    return error;
}
DWORD start_inspection() {
    if (stop || observer || worker) return ERROR_BUSY;
    stop = CreateEventW(nullptr, TRUE, FALSE, nullptr);
    if (!stop) return GetLastError();
    worker = CreateThread(nullptr, 0, tcp::run, stop, 0, nullptr);
    DWORD error = worker ? ERROR_SUCCESS : GetLastError();
    if (error == ERROR_SUCCESS) observer = start_observer(stop);
    if (!error && !observer) error = ERROR_NOT_ENOUGH_MEMORY;
    if (error != ERROR_SUCCESS) { const auto cleanup = stop_inspection(); return cleanup ? cleanup : error; }
    return ERROR_SUCCESS;
}
DWORD stop_inspection() {
    if (!stop) return ERROR_SUCCESS;
    if (!SetEvent(stop)) return GetLastError();
    const auto deadline = GetTickCount64() + 5000;
    if (const auto error = join_service(observer, deadline)) return error;
    if (const auto error = join_service(worker, deadline)) return error;
    return close_service_handles();
}
}
