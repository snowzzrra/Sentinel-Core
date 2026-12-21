#pragma once
#include "protocol_v2.h"
#include "win_io.h"
#include <algorithm>

namespace sentinel::v2 {
class Stream {
public:
    virtual ~Stream() = default;
    virtual DWORD transfer(bool write, void* data, DWORD size, DWORD& count, DWORD timeout) = 0;

    DWORD exact(bool write, void* data, DWORD size, uint64_t deadline) {
        auto* bytes = static_cast<uint8_t*>(data);
        DWORD offset = 0;
        while (offset < size) {
            const auto timeout = remaining(deadline);
            if (!timeout) return ERROR_TIMEOUT;
            DWORD count = 0;
            const auto error = transfer(write, bytes + offset, size - offset, count, timeout);
            if (error != ERROR_SUCCESS) return error;
            if (!count || count > size - offset) return ERROR_INVALID_DATA;
            offset += count;
        }
        return ERROR_SUCCESS;
    }
    DWORD read_frame(wire_header_2& header, Bytes& bytes, bool response, uint64_t deadline = UINT64_MAX) {
        bytes.resize(header_size_2);
        DWORD count = 0;
        const auto wait = deadline == UINT64_MAX ? INFINITE : remaining(deadline);
        auto error = transfer(false, bytes.data(), 1, count, wait);
        if (error != ERROR_SUCCESS) return error;
        if (count != 1) return ERROR_INVALID_DATA;
        const auto end = std::min<uint64_t>(deadline, GetTickCount64() + partial_frame_deadline_ms);
        error = exact(false, bytes.data() + 1, header_size_2 - 1, end);
        if (error != ERROR_SUCCESS) return error;
        if (!v2::header(bytes, header, response)) return ERROR_INVALID_DATA;
        bytes.resize(header.payload_length);
        return exact(false, bytes.data(), header.payload_length, end);
    }
    DWORD write_frame(Bytes& bytes, uint64_t deadline) {
        if (bytes.size() < header_size_2 || bytes.size() > max_frame) return ERROR_INVALID_DATA;
        return exact(true, bytes.data(), static_cast<DWORD>(bytes.size()), deadline);
    }
    DWORD exchange(Bytes& bytes, wire_header_2& header, uint64_t deadline) {
        const auto error = write_frame(bytes, deadline);
        if (error != ERROR_SUCCESS) return error;
        return read_frame(header, bytes, true, deadline);
    }
};
}
