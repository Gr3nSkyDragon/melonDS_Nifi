/*
    Copyright 2016-2026 melonDS team

    This file is part of melonDS.

    melonDS is free software: you can redistribute it and/or modify it under
    the terms of the GNU General Public License as published by the Free
    Software Foundation, either version 3 of the License, or (at your option)
    any later version.

    melonDS is distributed in the hope that it will be useful, but WITHOUT ANY
    WARRANTY; without even the implied warranty of MERCHANTABILITY or FITNESS
    FOR A PARTICULAR PURPOSE. See the GNU General Public License for more details.

    You should have received a copy of the GNU General Public License along
    with melonDS. If not, see http://www.gnu.org/licenses/.
*/

#include "ldnd-pipe.h"

#include <chrono>
#include <cstring>

#ifdef _WIN32
#include <windows.h>
#endif

namespace melonDS::Ldnd
{

namespace
{

constexpr size_t kHeaderLength = 21;
constexpr uint32_t kMaxBlob = 262144;
constexpr int kRequestTimeoutMs = 5000;

void PutU32(uint8_t* out, uint32_t v)
{
    out[0] = (uint8_t)v;
    out[1] = (uint8_t)(v >> 8);
    out[2] = (uint8_t)(v >> 16);
    out[3] = (uint8_t)(v >> 24);
}

uint32_t GetU32(const uint8_t* in)
{
    return in[0] | (in[1] << 8) | (in[2] << 16) | ((uint32_t)in[3] << 24);
}

}

Pipe::Pipe() = default;

Pipe::~Pipe()
{
    Close();
}

void Pipe::Fail(const std::string& why)
{
    {
        std::lock_guard<std::mutex> lock(StateLock);
        if (!Failed) LastError = why;
        Failed = true;
    }
    StateCv.notify_all();
}

#ifdef _WIN32

bool Pipe::Open(const std::string& path)
{
    Close();
    const std::string name = path.empty() ? "\\\\.\\pipe\\ldnd" : path;
    HANDLE pipe = INVALID_HANDLE_VALUE;
    for (int attempt = 0; attempt < 5; attempt++)
    {
        pipe = CreateFileA(name.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr, OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
        if (pipe != INVALID_HANDLE_VALUE || GetLastError() != ERROR_PIPE_BUSY) break;
        WaitNamedPipeA(name.c_str(), 1000);
    }
    if (pipe == INVALID_HANDLE_VALUE)
    {
        const DWORD error = GetLastError();
        LastError = error == ERROR_FILE_NOT_FOUND ? name + " does not exist: ldnd.exe is not running"
                    : error == ERROR_PIPE_BUSY    ? name + " stayed busy: another program (Azahar?) has ldnd.exe"
                                                  : "could not open " + name + " (Windows error " + std::to_string(error) + ")";
        return false;
    }
    DWORD mode = PIPE_READMODE_BYTE;
    SetNamedPipeHandleState(pipe, &mode, nullptr, nullptr);
    Handle = pipe;
    ReadEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    WriteEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    StopEvent = CreateEventA(nullptr, TRUE, FALSE, nullptr);
    NextSid = 0;
    Failed = false;
    LastError.clear();
    HaveReply = false;
    Pending.clear();
    HandlerSid = 0;
    Handler = nullptr;
    Opened = true;
    Reader = std::thread([this] { ReaderLoop(); });
    return true;
}

void Pipe::Close()
{
    if (!Opened) return;
    SetEvent((HANDLE)StopEvent);
    if (Reader.joinable()) Reader.join();
    CloseHandle((HANDLE)Handle);
    CloseHandle((HANDLE)ReadEvent);
    CloseHandle((HANDLE)WriteEvent);
    CloseHandle((HANDLE)StopEvent);
    Handle = ReadEvent = WriteEvent = StopEvent = nullptr;
    Opened = false;
    {
        std::lock_guard<std::mutex> lock(StateLock);
        Pending.clear();
        Handler = nullptr;
    }
    StateCv.notify_all();
}

bool Pipe::Write(Op op, uint32_t sid, uint32_t a0, uint32_t a1, uint32_t a2, const uint8_t* blob, size_t length)
{
    if (!IsOpen()) return false;
    if (length > kMaxBlob) return false;
    // One buffer, one write: two writers' frames can never interleave, and a frame is a single USB-sized hop for ldnd.
    std::vector<uint8_t> frame(kHeaderLength + length);
    frame[0] = (uint8_t)op;
    PutU32(&frame[1], sid);
    PutU32(&frame[5], a0);
    PutU32(&frame[9], a1);
    PutU32(&frame[13], a2);
    PutU32(&frame[17], (uint32_t)length);
    if (length) std::memcpy(&frame[kHeaderLength], blob, length);

    std::lock_guard<std::mutex> lock(WriteLock);
    size_t done = 0;
    while (done < frame.size())
    {
        OVERLAPPED ov = {};
        ov.hEvent = (HANDLE)WriteEvent;
        ResetEvent(ov.hEvent);
        DWORD written = 0;
        if (!WriteFile((HANDLE)Handle, &frame[done], (DWORD)(frame.size() - done), nullptr, &ov) && GetLastError() != ERROR_IO_PENDING)
        {
            Fail("writing to ldnd failed (Windows error " + std::to_string(GetLastError()) + "): ldnd.exe closed?");
            return false;
        }
        if (!GetOverlappedResult((HANDLE)Handle, &ov, &written, TRUE) || written == 0)
        {
            Fail("writing to ldnd failed (Windows error " + std::to_string(GetLastError()) + "): ldnd.exe closed?");
            return false;
        }
        done += written;
    }
    return true;
}

bool Pipe::ReadExact(uint8_t* data, size_t length)
{
    while (length)
    {
        OVERLAPPED ov = {};
        ov.hEvent = (HANDLE)ReadEvent;
        ResetEvent(ov.hEvent);
        DWORD got = 0;
        if (!ReadFile((HANDLE)Handle, data, (DWORD)length, nullptr, &ov) && GetLastError() != ERROR_IO_PENDING)
        {
            Fail("reading from ldnd failed (Windows error " + std::to_string(GetLastError()) + "): ldnd.exe closed?");
            return false;
        }
        HANDLE waits[2] = {(HANDLE)ReadEvent, (HANDLE)StopEvent};
        if (WaitForMultipleObjects(2, waits, FALSE, INFINITE) != WAIT_OBJECT_0)
        {
            CancelIoEx((HANDLE)Handle, &ov);
            GetOverlappedResult((HANDLE)Handle, &ov, &got, TRUE);
            return false;
        }
        if (!GetOverlappedResult((HANDLE)Handle, &ov, &got, FALSE) || got == 0)
        {
            Fail("reading from ldnd failed (Windows error " + std::to_string(GetLastError()) + "): ldnd.exe closed?");
            return false;
        }
        data += got;
        length -= got;
    }
    return true;
}

#else

bool Pipe::Open(const std::string& path)
{
    (void)path;
    LastError = "ldnd.exe is Windows only";
    return false;
}

void Pipe::Close() {}

bool Pipe::Write(Op, uint32_t, uint32_t, uint32_t, uint32_t, const uint8_t*, size_t)
{
    return false;
}

bool Pipe::ReadExact(uint8_t*, size_t)
{
    return false;
}

#endif

void Pipe::ReaderLoop()
{
    std::vector<uint8_t> blob;
    for (;;)
    {
        uint8_t header[kHeaderLength];
        if (!ReadExact(header, sizeof(header))) break;
        const Op op = (Op)header[0];
        const uint32_t sid = GetU32(&header[1]);
        const uint32_t a0 = GetU32(&header[5]);
        const uint32_t length = GetU32(&header[17]);
        if (length > kMaxBlob)
        {
            Fail("ldnd sent a frame of " + std::to_string(length) + " bytes: not the legacy ldnd.exe protocol (ldnrs?)");
            break;
        }
        blob.resize(length);
        if (length && !ReadExact(blob.data(), length)) break;

        if (op == Op::Data)
        {
            DataHandler handler;
            {
                std::lock_guard<std::mutex> lock(StateLock);
                if (sid == HandlerSid) handler = Handler;
                else
                {
                    auto& queue = Pending[sid];
                    if (queue.size() < 256) queue.push_back(blob);
                }
            }
            if (handler) handler(blob.data(), blob.size());
            else StateCv.notify_all();
        }
        else if (op == Op::Reply)
        {
            {
                std::lock_guard<std::mutex> lock(StateLock);
                HaveReply = true;
                ReplySid = sid;
                ReplyError = a0;
                ReplyBlob = blob;
            }
            StateCv.notify_all();
        }
    }
    if (!Failed) Fail("the connection to ldnd closed");
}

bool Pipe::Request(Op op, uint32_t sid, uint32_t a0, uint32_t a1, uint32_t a2, const std::vector<uint8_t>& blob,
                   std::vector<uint8_t>* replyBlob, const char* what)
{
    std::lock_guard<std::mutex> request(RequestLock);
    {
        std::lock_guard<std::mutex> lock(StateLock);
        HaveReply = false;
    }
    if (!Write(op, sid, a0, a1, a2, blob.data(), blob.size())) return false;
    std::unique_lock<std::mutex> lock(StateLock);
    if (!StateCv.wait_for(lock, std::chrono::milliseconds(kRequestTimeoutMs), [&] { return HaveReply || Failed; }))
    {
        LastError = std::string("ldnd did not answer ") + what;
        return false;
    }
    if (Failed) return false;
    HaveReply = false;
    if (ReplySid != sid)
    {
        LastError = std::string("ldnd answered ") + what + " for another socket";
        return false;
    }
    if (ReplyError != 0)
    {
        LastError = std::string("ldnd refused ") + what + " (error " + std::to_string(ReplyError) + ")";
        return false;
    }
    if (replyBlob) *replyBlob = ReplyBlob;
    return true;
}

bool Pipe::Socket(int domain, int type, int protocol, uint32_t& sid)
{
    sid = ++NextSid;
    if (!sid) sid = ++NextSid;
    return Request(Op::Socket, sid, (uint32_t)domain, (uint32_t)type, (uint32_t)protocol, {}, nullptr, "socket()");
}

bool Pipe::Bind(uint32_t sid, const std::vector<uint8_t>& sockaddr)
{
    return Request(Op::Bind, sid, 0, 0, 0, sockaddr, nullptr, "bind()");
}

bool Pipe::GetSockName(uint32_t sid, std::vector<uint8_t>& sockaddr)
{
    return Request(Op::GetSockName, sid, 0, 0, 0, {}, &sockaddr, "getsockname()");
}

bool Pipe::Start(uint32_t sid)
{
    return Request(Op::Start, sid, 0, 0, 0, {}, nullptr, "start");
}

bool Pipe::SendTo(uint32_t sid, const uint8_t* data, size_t length)
{
    return Write(Op::SendTo, sid, 0, 0, 0, data, length);
}

void Pipe::CloseSocket(uint32_t sid)
{
    {
        std::lock_guard<std::mutex> lock(StateLock);
        Pending.erase(sid);
        if (HandlerSid == sid)
        {
            HandlerSid = 0;
            Handler = nullptr;
        }
    }
    Write(Op::Close, sid, 0, 0, 0, nullptr, 0);
}

bool Pipe::TakeData(uint32_t sid, std::vector<uint8_t>& data, int timeoutMs)
{
    std::unique_lock<std::mutex> lock(StateLock);
    const auto ready = [&] {
        auto it = Pending.find(sid);
        return Failed || (it != Pending.end() && !it->second.empty());
    };
    if (!StateCv.wait_for(lock, std::chrono::milliseconds(timeoutMs), ready) || Failed)
    {
        if (!Failed) LastError = "ldnd's kernel did not answer in time";
        return false;
    }
    auto& queue = Pending[sid];
    data = std::move(queue.front());
    queue.pop_front();
    return true;
}

void Pipe::SetDataHandler(uint32_t sid, DataHandler handler)
{
    std::lock_guard<std::mutex> lock(StateLock);
    HandlerSid = sid;
    Handler = std::move(handler);
    Pending.erase(sid);
}

}
