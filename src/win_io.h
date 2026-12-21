#pragma once
#include <windows.h>
#include <cstdint>

namespace sentinel {
struct Handle {
    HANDLE value = nullptr;
    explicit Handle(HANDLE v = nullptr) : value(v) {}
    ~Handle() { if (value && value != INVALID_HANDLE_VALUE) CloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
    explicit operator bool() const { return value && value != INVALID_HANDLE_VALUE; }
};
inline DWORD remaining(ULONGLONG deadline) {
    const auto now = GetTickCount64();
    return now < deadline ? static_cast<DWORD>(deadline - now) : 0;
}
inline bool process_time(HANDLE process, uint64_t& value) {
    FILETIME created{}, exit{}, kernel{}, user{};
    if (!GetProcessTimes(process, &created, &exit, &kernel, &user)) return false;
    value = (uint64_t(created.dwHighDateTime) << 32) | created.dwLowDateTime;
    return true;
}
inline DWORD finish_io(HANDLE file, OVERLAPPED& ov, BOOL immediate, DWORD error,
                       HANDLE stop, DWORD timeout, DWORD& transferred) {
    if (immediate) return ERROR_SUCCESS;
    if (error != ERROR_IO_PENDING) return error;
    HANDLE events[] = {ov.hEvent, stop};
    const DWORD wait = WaitForMultipleObjects(stop ? 2u : 1u, events, FALSE, timeout);
    if (wait == WAIT_OBJECT_0) {
        return GetOverlappedResult(file, &ov, &transferred, FALSE) ? ERROR_SUCCESS : GetLastError();
    }
    const DWORD result = wait == WAIT_TIMEOUT ? ERROR_TIMEOUT :
        (wait == WAIT_OBJECT_0 + 1 ? ERROR_OPERATION_ABORTED : GetLastError());
    // keep the event and buffer alive until cancellation completes
    CancelIoEx(file, &ov);
    GetOverlappedResult(file, &ov, &transferred, TRUE);
    return result;
}
inline DWORD join_service(HANDLE thread, ULONGLONG deadline) {
    if (!thread) return ERROR_SUCCESS;
    const auto wait = WaitForSingleObject(thread, remaining(deadline));
    if (wait == WAIT_OBJECT_0) return ERROR_SUCCESS;
    return wait == WAIT_TIMEOUT ? ERROR_TIMEOUT : GetLastError();
}
}
