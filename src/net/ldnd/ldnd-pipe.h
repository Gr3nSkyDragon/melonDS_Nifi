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

#ifndef LDND_PIPE_H
#define LDND_PIPE_H

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace melonDS::Ldnd
{

// The pipe of the legacy ldnd.exe (0.0.5, unlimitedcoder2's, run as `ldnd.exe --usb VID:PID --firmware <linux-firmware dir>`):
// a Linux kernel with the USB Wi-Fi adapter's driver, whose sockets it lends out over \\.\pipe\ldnd. Not ldnrs (protocol 7, the
// one mGBA-LDN speaks): that one only does Switch LDN. The same protocol as Azahar-UDS's uds_real/ldnd_protocol.h.
//
// Frames are `u8 op, u32 socket, u32 arg0, u32 arg1, u32 arg2, u32 blob length` (little endian, 21 bytes), then the blob.
// Socket, Bind, SetSockOpt, GetSockName and Start are answered by a Reply; SendTo and Close are not. What a started socket
// receives comes as Data frames, unasked.
//
// The pipe is opened overlapped, so the reader thread's read and any thread's write do not wait on each other: a frame to
// transmit goes out at once whatever the reader is doing. Requests (those with a Reply) are made by one thread at a time.
enum class Op : uint8_t
{
    Socket = 1,
    Bind = 2,
    SetSockOpt = 3,
    GetSockName = 4,
    Start = 5,
    SendTo = 6,
    Close = 7,
    Reply = 8,
    Data = 9,
};

class Pipe
{
public:
    // What a socket received, on the reader thread. Only for the socket given to SetDataHandler; every other socket's data waits
    // for TakeData.
    using DataHandler = std::function<void(const uint8_t* data, size_t length)>;

    Pipe();
    ~Pipe();
    Pipe(const Pipe&) = delete;
    Pipe& operator=(const Pipe&) = delete;

    // Opens the pipe (empty: \\.\pipe\ldnd) and starts the reader. False with Error() set when ldnd.exe is not running.
    bool Open(const std::string& path = "");
    void Close();
    bool IsOpen() const { return Opened && !Failed; }
    const std::string& Error() const { return LastError; }

    // Linux socket calls, in ldnd's kernel. Each returns false (Error() says why) on a refusal, a timeout or a broken pipe.
    bool Socket(int domain, int type, int protocol, uint32_t& sid);
    bool Bind(uint32_t sid, const std::vector<uint8_t>& sockaddr);
    bool GetSockName(uint32_t sid, std::vector<uint8_t>& sockaddr);
    bool Start(uint32_t sid);
    // Fire and forget, from any thread.
    bool SendTo(uint32_t sid, const uint8_t* data, size_t length);
    void CloseSocket(uint32_t sid);

    // The next datagram a socket without a handler received, waiting up to timeoutMs.
    bool TakeData(uint32_t sid, std::vector<uint8_t>& data, int timeoutMs);
    void SetDataHandler(uint32_t sid, DataHandler handler);

private:
    bool Request(Op op, uint32_t sid, uint32_t a0, uint32_t a1, uint32_t a2, const std::vector<uint8_t>& blob,
                 std::vector<uint8_t>* replyBlob, const char* what);
    bool Write(Op op, uint32_t sid, uint32_t a0, uint32_t a1, uint32_t a2, const uint8_t* blob, size_t length);
    bool ReadExact(uint8_t* data, size_t length);
    void ReaderLoop();
    void Fail(const std::string& why);

    void* Handle = nullptr; // HANDLE
    void* ReadEvent = nullptr;
    void* WriteEvent = nullptr;
    void* StopEvent = nullptr;
    std::atomic<bool> Opened{false};
    std::atomic<bool> Failed{false};
    std::string LastError;
    uint32_t NextSid = 0;

    std::mutex WriteLock;
    std::mutex RequestLock; // one request at a time

    std::thread Reader;
    std::mutex StateLock;
    std::condition_variable StateCv;
    bool HaveReply = false;
    uint32_t ReplySid = 0, ReplyError = 0;
    std::vector<uint8_t> ReplyBlob;
    std::map<uint32_t, std::deque<std::vector<uint8_t>>> Pending;
    uint32_t HandlerSid = 0;
    DataHandler Handler;
};

}

#endif // LDND_PIPE_H
