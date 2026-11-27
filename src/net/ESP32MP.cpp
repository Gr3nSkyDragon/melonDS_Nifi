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

#include "ESP32MP.h"

#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>

#include "Platform.h"
#include "esp32/uds-esp32.h"

namespace melonDS
{

using Platform::Log;
using Platform::LogLevel;

namespace
{

const u8 kMpCmd[6] = {0x03, 0x09, 0xBF, 0x00, 0x00, 0x00};
const u8 kMpAck[6] = {0x03, 0x09, 0xBF, 0x00, 0x00, 0x03};
const u8 kMpReply[6] = {0x03, 0x09, 0xBF, 0x00, 0x00, 0x10};
constexpr int kReplySlot = 1024; // melonDS's MPClientReplies: one per AID

bool MacEqual(const u8* a, const u8* b) { return std::memcmp(a, b, 6) == 0; }

u64 MacKey(const u8* mac)
{
    u64 key = 0;
    for (int i = 0; i < 6; i++) key = (key << 8) | mac[i];
    return key;
}

int EnvInt(const char* name, int fallback)
{
    const char* value = std::getenv(name);
    return (value && *value) ? std::atoi(value) : fallback;
}

void RxTrampoline(void* context, const UDSEsp32NifiRx* rx) { static_cast<ESP32MP*>(context)->OnRx(rx); }
void TxTrampoline(void* context, const UDSEsp32NifiTx* tx) { static_cast<ESP32MP*>(context)->OnTx(tx); }
void StatusTrampoline(void* context, uint8_t type, int32_t result) { static_cast<ESP32MP*>(context)->OnStatus(type, result); }
void TxDoneTrampoline(void* context, bool acked, const uint8_t* frame, size_t copied, size_t length)
{
    (void)length;
    static_cast<ESP32MP*>(context)->OnTxDone(acked, frame, copied);
}
void LogTrampoline(void* context, const char* text, size_t length)
{
    (void)context;
    Log(LogLevel::Debug, "esp32: %.*s\n", (int)length, text);
}

// A melonDS frame: 12-byte header (rate at 8, channel at 9, frame length at 10), then the MPDU and its FCS.
struct Frame
{
    const u8* mpdu;
    int length; // without the FCS
    u8 rate;    // 0x0A 1 Mbps, 0x14 2 Mbps
    u8 channel;
};

bool ParseFrame(const u8* data, int len, Frame& out)
{
    if (len < 12 + 24) return false;
    const int framelen = data[10] | (data[11] << 8);
    if (framelen > len - 12 || framelen < 24 + 4) return false;
    out.mpdu = data + 12;
    out.length = framelen - 4;
    out.rate = data[8];
    out.channel = data[9];
    return true;
}

}

std::string ESP32MP::ConfigPort;

ESP32MP::ESP32MP() noexcept
{
    const char* port = std::getenv("MELONDS_NIFI_ESP32");
    if (!port || !*port) port = ConfigPort.c_str();
    if (*port && std::strcmp(port, "auto") != 0) PortName = port;
    const char* ack = std::getenv("MELONDS_NIFI_ACK");
    if (ack && std::strcmp(ack, "optimistic") == 0) AckMode = UDS_ESP32_NIFI_ACK_FIXED | UDS_ESP32_NIFI_ACK_OPTIMISTIC;
    else if (ack && std::strcmp(ack, "pessimistic") == 0) AckMode = UDS_ESP32_NIFI_ACK_FIXED;
    else AckMode = UDS_ESP32_NIFI_ACK_REPLY; // the true bitmask, once the reply has been heard
    AckDelayUs = (u16)EnvInt("MELONDS_NIFI_ACK_DELAY", AckMode == UDS_ESP32_NIFI_ACK_REPLY ? 2000 : 150);
    ReplyTimeoutMs = EnvInt("MELONDS_NIFI_REPLY_TIMEOUT", 30);
    const char* count = std::getenv("MELONDS_NIFI_ACK_COUNT");
    if (count && std::strcmp(count, "melonds") == 0) AckCountFromMelonDS = true;
    else if (count && *count) AckCount = (u16)std::strtoul(count, nullptr, 0);
    QuickAuth = EnvInt("MELONDS_NIFI_QUICK_AUTH", 1) != 0;
}

ESP32MP::~ESP32MP() noexcept
{
    Close();
}

void ESP32MP::OpenLogs()
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (LogFile) return;
    const char* dirEnv = std::getenv("MELONDS_NIFI_LOG_DIR");
    std::filesystem::path dir = (dirEnv && *dirEnv) ? dirEnv : "nifi-logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char stamp[32];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "nifi-%Y%m%d-%H%M%S", std::localtime(&now));
    const std::filesystem::path log = dir / (std::string(stamp) + ".log");
    const std::filesystem::path pcap = dir / (std::string(stamp) + ".pcap");
    LogFile = std::fopen(log.string().c_str(), "w");
    PcapFile = std::fopen(pcap.string().c_str(), "wb");
    if (PcapFile)
    {
        // pcap, microseconds, LINKTYPE_IEEE802_11 (105): frames without their FCS.
        const u32 header[6] = {0xA1B2C3D4, 0x00040002, 0, 0, 65535, 105};
        std::fwrite(header, sizeof(header), 1, PcapFile);
        std::fflush(PcapFile);
    }
    LogStart = std::chrono::steady_clock::now();
    Log(LogLevel::Info, "ESP32 NiFi: logging to %s and .pcap\n", log.string().c_str());
}

void ESP32MP::CloseLogs()
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (LogFile) std::fclose(LogFile);
    if (PcapFile) std::fclose(PcapFile);
    LogFile = nullptr;
    PcapFile = nullptr;
}

void ESP32MP::LogLine(const char* fmt, ...)
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (!LogFile) return;
    const double t = std::chrono::duration<double>(std::chrono::steady_clock::now() - LogStart).count();
    std::fprintf(LogFile, "%10.4f ", t);
    va_list args;
    va_start(args, fmt);
    std::vfprintf(LogFile, fmt, args);
    va_end(args);
    std::fputc('\n', LogFile);
    std::fflush(LogFile); // a stall or a crash keeps everything up to it
}

void ESP32MP::PcapFrame(const u8* mpdu, size_t length)
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (!PcapFile || !length) return;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const u32 record[4] = {(u32)(us / 1000000), (u32)(us % 1000000), (u32)length, (u32)length};
    std::fwrite(record, sizeof(record), 1, PcapFile);
    std::fwrite(mpdu, length, 1, PcapFile);
    std::fflush(PcapFile);
}

bool ESP32MP::Open()
{
    Esp = std::make_unique<UDSEsp32>();
    std::memset(Esp.get(), 0, sizeof(UDSEsp32));
    UDSEsp32Handlers handlers = {};
    handlers.context = this;
    handlers.nifiRx = RxTrampoline;
    handlers.nifiTx = TxTrampoline;
    handlers.status = StatusTrampoline;
    handlers.txDoneFrame = TxDoneTrampoline;
    handlers.log = LogTrampoline;
    if (!udsEsp32Open(Esp.get(), PortName.empty() ? nullptr : PortName.c_str(), &handlers))
    {
        Log(LogLevel::Error, "ESP32 NiFi: no board found (set MELONDS_NIFI_ESP32 to its port)\n");
        Esp.reset();
        return false;
    }
    if (!udsEsp32WaitReady(Esp.get(), 5000))
    {
        Log(LogLevel::Error, "ESP32 NiFi: the board did not answer\n");
        udsEsp32Close(Esp.get());
        Esp.reset();
        return false;
    }
    if (!udsEsp32HasNifiHost(Esp.get()))
    {
        Log(LogLevel::Error, "ESP32 NiFi: firmware %u.%u has no DS host mode (feature 0x10): flash esp32-uds-bridge's uds line "
            "with this release's firmware (uds-esp32-setup, \"3DS + DS\")\n", Esp->info.major, Esp->info.minor);
        udsEsp32Close(Esp.get());
        Esp.reset();
        return false;
    }
    Log(LogLevel::Info, "ESP32 NiFi: board ready, firmware %u.%u; ACK %s %u us after the CMD's transmit-done; replies waited for %d ms\n",
        Esp->info.major, Esp->info.minor,
        AckMode == UDS_ESP32_NIFI_ACK_REPLY                 ? "on the reply, or"
        : (AckMode & UDS_ESP32_NIFI_ACK_OPTIMISTIC) ? "optimistic,"
                                                    : "pessimistic,",
        AckDelayUs, ReplyTimeoutMs);
    Ready = true;
    Running = true;
    LastReport = std::chrono::steady_clock::now();
    OpenLogs();
    LogLine("board ready, firmware %u.%u; ACK mode %02X, delay %u us, count %s%04X; reply timeout %d ms; quick authentication %s",
            Esp->info.major, Esp->info.minor, AckMode, AckDelayUs, AckCountFromMelonDS ? "melonDS's, first " : "", AckCount,
            ReplyTimeoutMs, QuickAuth ? "on" : "off");
    Reader = std::thread([this] { ReaderLoop(); });
    return true;
}

void ESP32MP::Close()
{
    Running = false;
    if (Reader.joinable()) Reader.join();
    if (Esp)
    {
        std::lock_guard<std::mutex> lock(PortLock);
        if (Ready) udsEsp32Stop(Esp.get());
        udsEsp32Close(Esp.get());
        Esp.reset();
    }
    Ready = false;
    Hosting = false;
    LastBeacon.clear();
    LogLine("closed");
    CloseLogs();
}

void ESP32MP::PollBoard()
{
    std::lock_guard<std::mutex> lock(PortLock);
    if (Esp && !udsEsp32Poll(Esp.get()) && Ready)
    {
        Log(LogLevel::Error, "ESP32 NiFi: the board's port failed\n");
        Ready = false;
    }
}

void ESP32MP::ReaderLoop()
{
    while (Running)
    {
        PollBoard();
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
}

void ESP32MP::Process()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - LastReport < std::chrono::seconds(5)) return;
    LastReport = now;
    if (Hosting && CmdsSent)
    {
        Log(LogLevel::Info,
            "ESP32 NiFi: %u CMDs, %u replies, %u CMDs without one; exchange %.1f ms on average, %.1f at most; %u not reported in "
            "time, %u refused by the board, %u late replies dropped; %u frames in, %u out\n",
            CmdsSent, RepliesHeard, RepliesMissed, Exchanges ? ExchangeMsTotal / Exchanges : 0.0, ExchangeMsMax, CmdTimeouts, CmdsRefused,
            LateReplies, FramesIn, FramesOut);
        LogLine("status: %u CMDs, %u replies, %u without; exchange avg %.2f max %.2f ms; %u not reported, %u refused, %u late; "
                "%u frames in, %u out",
                CmdsSent, RepliesHeard, RepliesMissed, Exchanges ? ExchangeMsTotal / Exchanges : 0.0, ExchangeMsMax, CmdTimeouts,
                CmdsRefused, LateReplies, FramesIn, FramesOut);
        Exchanges = 0;
        ExchangeMsTotal = 0;
        ExchangeMsMax = 0;
    }
}

void ESP32MP::Begin(int inst)
{
    (void)inst;
    if (Users++ == 0 && !Ready) Open();
}

void ESP32MP::End(int inst)
{
    (void)inst;
    if (Users > 0 && --Users == 0) Close();
}

void ESP32MP::StartHost(u8 channel, const u8* mac, u16 beaconTu)
{
    // Under PortLock.
    if (!udsEsp32NifiHost(Esp.get(), channel, 0, mac, beaconTu)) return;
    Hosting = true;
    Channel = channel;
    BeaconTu = beaconTu;
    std::memcpy(HostMac, mac, 6);
    LastBeacon.clear();
    Log(LogLevel::Info, "ESP32 NiFi: hosting as %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU\n", mac[0], mac[1],
        mac[2], mac[3], mac[4], mac[5], channel, beaconTu);
    LogLine("hosting as %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU", mac[0], mac[1], mac[2], mac[3], mac[4],
            mac[5], channel, beaconTu);
}

int ESP32MP::SendPacket(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!Ready || !ParseFrame(data, len, f)) return 0;
    const u16 fc = f.mpdu[0] | (f.mpdu[1] << 8);
    std::lock_guard<std::mutex> lock(PortLock);
    if ((fc & 0x00FC) == 0x0080 && f.length >= 36)
    {
        // A beacon: sent as it comes, not as a template on the board's timer. A DS in the Union Room hosts in bursts (six beacons,
        // about 0.3 s) between scans of the other channels, with a beacon that changes every time; a board beaconing on its own
        // advertised the room while melonDS was elsewhere, and the retail DS's joins then went unanswered. The board follows the
        // emulated DS's address (a restart of its host mode) and channel (a channel switch only).
        const u16 tu = f.mpdu[32] | (f.mpdu[33] << 8);
        if (!Hosting || !MacEqual(f.mpdu + 10, HostMac))
        {
            StartHost(f.channel, f.mpdu + 10, tu);
            static const u8 kNone = 0;
            udsEsp32SetBeacon(Esp.get(), &kNone, 0); // no template: the board sends no beacon of its own
        }
        else if (f.channel != Channel)
        {
            udsEsp32SetChannel(Esp.get(), f.channel);
            LogLine("channel %u -> %u", Channel, f.channel);
            Channel = f.channel;
        }
        udsEsp32TxFrame(Esp.get(), 0, f.rate == 0x14 ? 4 : 2, f.mpdu, f.length);
        PcapFrame(f.mpdu, f.length);
        const auto now = std::chrono::steady_clock::now();
        if (now - LastBeaconAt > std::chrono::milliseconds(200))
            LogLine("beacon burst on channel %u (interval %u TU, %d B)", f.channel, tu, f.length);
        LastBeaconAt = now;
        return len;
    }
    if (!Hosting) return 0; // a host beacons before anything else
    if ((fc & 0x00FC) == 0x00B0 && f.length >= 30 && (f.mpdu[26] | (f.mpdu[27] << 8)) == 2)
    {
        // melonDS's own answer to an authentication the bridge has answered already (QuickAuth): not sent again.
        std::lock_guard<std::mutex> qlock(QueueLock);
        auto it = QuickAuthAt.find(MacKey(f.mpdu + 4));
        if (it != QuickAuthAt.end() && std::chrono::steady_clock::now() - it->second < std::chrono::seconds(2))
        {
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - it->second).count();
            QuickAuthAt.erase(it);
            LogLine("melonDS's authentication response (status %u) dropped: answered %.1f ms earlier", f.mpdu[28] | (f.mpdu[29] << 8), ms);
            return len;
        }
    }
    if ((fc & 0x00FC) == 0x0010 && f.length >= 30)
    {
        // An association response: the client's AID, for its replies.
        const u16 aid = (f.mpdu[28] | (f.mpdu[29] << 8)) & 0x3FFF;
        std::lock_guard<std::mutex> qlock(QueueLock);
        if (aid >= 1 && aid <= 15) ClientAid[MacKey(f.mpdu + 4)] = aid;
    }
    udsEsp32TxFrame(Esp.get(), 0, f.rate == 0x14 ? 4 : 2, f.mpdu, f.length);
    FramesOut++;
    PcapFrame(f.mpdu, f.length);
    LogLine("out: fc %04X to %02X:%02X:%02X:%02X:%02X:%02X, %d B at %s", fc, f.mpdu[4], f.mpdu[5], f.mpdu[6], f.mpdu[7], f.mpdu[8],
            f.mpdu[9], f.length, f.rate == 0x14 ? "2M" : "1M");
    return len;
}

int ESP32MP::RecvPacket(int inst, u8* data, u64* timestamp)
{
    (void)inst;
    std::lock_guard<std::mutex> lock(QueueLock);
    if (Packets.empty()) return 0;
    std::vector<u8> packet = std::move(Packets.front());
    Packets.pop_front();
    std::memcpy(data, packet.data(), packet.size());
    if (timestamp) *timestamp = 0; // no sync to keep: the frame is delivered as it comes
    return (int)packet.size();
}

int ESP32MP::SendCmd(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!Ready || !Hosting || !ParseFrame(data, len, f)) return 0;
    {
        std::lock_guard<std::mutex> qlock(QueueLock);
        for (auto& r : Replies) r.clear();
        ReplyMask = 0;
        AwaitingReplies = true;
        CmdSeq = (u16)((f.mpdu[22] | (f.mpdu[23] << 8)) >> 4);
        CmdReported = false;
        CmdSentAt = std::chrono::steady_clock::now();
    }
    std::lock_guard<std::mutex> lock(PortLock);
    udsEsp32NifiCmd(Esp.get(), AckMode, AckDelayUs, AckCount, f.mpdu, f.length);
    CmdsSent++;
    PcapFrame(f.mpdu, f.length);
    return len;
}

int ESP32MP::SendReply(int inst, u8* data, int len, u64 timestamp, u16 aid)
{
    // melonDS as the client of a retail host: not possible through the board (the reply is due a SIFS after the CMD).
    (void)inst;
    (void)data;
    (void)len;
    (void)timestamp;
    (void)aid;
    return 0;
}

int ESP32MP::SendAck(int inst, u8* data, int len, u64 timestamp)
{
    // The board has sent the ACK on the air already; melonDS's own only gives the count field for the next ones.
    (void)inst;
    (void)timestamp;
    Frame f;
    if (AckCountFromMelonDS && ParseFrame(data, len, f) && f.length >= 26) AckCount = f.mpdu[24] | (f.mpdu[25] << 8);
    return len;
}

int ESP32MP::RecvHostPacket(int inst, u8* data, u64* timestamp)
{
    (void)inst;
    (void)data;
    if (timestamp) *timestamp = 0;
    return 0;
}

u16 ESP32MP::RecvReplies(int inst, u8* data, u64 timestamp, u16 aidmask)
{
    (void)inst;
    (void)timestamp;
    if (!Ready) return 0;
    // Polled from here until the board reports this CMD: it does once the ACK is queued, after the replies it heard in time,
    // which come over USB ahead of the report. The timeout only covers a report that never comes.
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(ReplyTimeoutMs);
    bool reported = false;
    for (;;)
    {
        PollBoard();
        {
            std::lock_guard<std::mutex> qlock(QueueLock);
            reported = CmdReported || !AwaitingReplies;
        }
        if (reported || std::chrono::steady_clock::now() >= deadline) break;
        std::this_thread::yield();
    }
    std::lock_guard<std::mutex> qlock(QueueLock);
    if (AwaitingReplies)
    {
        const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - CmdSentAt).count();
        if (CmdReported)
        {
            Exchanges++;
            ExchangeMsTotal += ms;
            if (ms > ExchangeMsMax) ExchangeMsMax = ms;
        }
        else
            CmdTimeouts++;
        // A line per CMD: what melonDS asked for, whether the board heard a reply before its ACK, what melonDS got, how long it took.
        LogLine("CMD %4u wants %04X: board %s, melonDS got %04X, %.2f ms%s", CmdSeq, aidmask,
                !CmdReported ? "-" : LastCmdBoardHeard ? "heard" : "none", ReplyMask & aidmask, ms,
                CmdReported ? "" : "  NOT REPORTED");
    }
    AwaitingReplies = false;
    u16 got = ReplyMask & aidmask;
    for (int aid = 1; aid < 16; aid++)
    {
        if (!(got & (1 << aid))) continue;
        const std::vector<u8>& r = Replies[aid];
        std::memcpy(&data[(aid - 1) * kReplySlot], r.data(), r.size());
    }
    if (got) RepliesHeard++;
    else RepliesMissed++;
    return got;
}

void ESP32MP::OnRx(const UDSEsp32NifiRx* rx)
{
    if (rx->match == UDS_ESP32_NIFI_MATCH_ALL || (rx->flags & UDS_ESP32_NIFI_RX_ERROR)) return;
    const size_t withFcs = rx->length;
    const size_t mpduLength = (rx->flags & UDS_ESP32_NIFI_RX_FCS) ? withFcs - 4 : withFcs;
    if (mpduLength < 24 || withFcs > 0x948 - 12) return;
    const u8* m = rx->mpdu;
    // As melonDS takes it: 12-byte header (rate, channel, frame length with the FCS), then the frame.
    std::vector<u8> packet(12 + withFcs + ((rx->flags & UDS_ESP32_NIFI_RX_FCS) ? 0 : 4), 0);
    const bool twoMbps = rx->rate == 1 || rx->rate == 5;
    packet[8] = twoMbps ? 0x14 : 0x0A;
    packet[9] = rx->channel;
    const u16 framelen = (u16)(packet.size() - 12);
    packet[10] = (u8)framelen;
    packet[11] = (u8)(framelen >> 8);
    std::memcpy(packet.data() + 12, m, withFcs);
    PcapFrame(m, mpduLength);

    // An open-system authentication request to the emulated host: answered from here at once (QuickAuth). Under PortLock (this
    // runs inside udsEsp32Poll), so the board can be written to directly.
    if (QuickAuth && Hosting && mpduLength >= 30 && (m[0] & 0xFC) == 0xB0 && MacEqual(m + 4, HostMac) && (m[24] | (m[25] << 8)) == 0 &&
        (m[26] | (m[27] << 8)) == 1)
        QuickAuthenticate(m);

    std::lock_guard<std::mutex> lock(QueueLock);
    if (((m[0] >> 2) & 3) == 2 && MacEqual(m + 16, kMpReply))
    {
        // A client's reply to the CMD just sent: only until the board has reported that CMD (a later one came too late for its
        // ACK, which told the DS it was missed, and must not be taken for the next CMD's).
        if (!Hosting || !MacEqual(m + 4, HostMac)) return;
        if (!AwaitingReplies || CmdReported)
        {
            LateReplies++;
            LogLine("late reply from %02X:%02X:%02X:%02X:%02X:%02X (%zu B) after CMD %u's report: dropped", m[10], m[11], m[12], m[13],
                    m[14], m[15], mpduLength, CmdSeq);
            return;
        }
        auto it = ClientAid.find(MacKey(m + 10));
        const u16 aid = it != ClientAid.end() ? it->second : 1;
        if (packet.size() > kReplySlot) return;
        Replies[aid] = std::move(packet);
        ReplyMask |= (u16)(1 << aid);
        return;
    }
    if (MacEqual(m + 4, kMpCmd) || MacEqual(m + 4, kMpAck)) return; // another host's
    FramesIn++;
    const u16 fc = m[0] | (m[1] << 8);
    if ((fc & 0x00FC) != 0x0080 || MacEqual(m + 10, HostMac)) // other rooms' beacons: in the pcap only
        LogLine("in: fc %04X from %02X:%02X:%02X:%02X:%02X:%02X to %02X:%02X:%02X:%02X:%02X:%02X, %zu B, rssi %d", fc, m[10], m[11],
                m[12], m[13], m[14], m[15], m[4], m[5], m[6], m[7], m[8], m[9], mpduLength, rx->rssi);
    if (Packets.size() < 256) Packets.push_back(std::move(packet));
}

void ESP32MP::OnTxDone(bool acked, const u8* frame, size_t copied)
{
    if (copied < 24 || ((frame[0] >> 2) & 3) != 0) return;
    const u16 fc = frame[0] | (frame[1] << 8);
    const char* what = (fc & 0xFC) == 0xB0 ? "authentication" : (fc & 0xFC) == 0x10 ? "association response" : "management frame";
    LogLine("delivery: %s (fc %04X) to %02X:%02X:%02X:%02X:%02X:%02X %s", what, fc, frame[4], frame[5], frame[6], frame[7], frame[8],
            frame[9], acked ? "acknowledged" : "NOT ACKNOWLEDGED (the DS did not get it)");
}

void ESP32MP::QuickAuthenticate(const u8* request)
{
    // The answer an open-system host always gives: transaction 2, status 0. From the host's address, at 2 Mbps.
    u8 frame[30] = {};
    frame[0] = 0xB0; // authentication
    std::memcpy(frame + 4, request + 10, 6);
    std::memcpy(frame + 10, HostMac, 6);
    std::memcpy(frame + 16, HostMac, 6);
    const u16 sc = (u16)((MgmtSeq++ & 0x0FFF) << 4);
    frame[22] = (u8)sc;
    frame[23] = (u8)(sc >> 8);
    frame[26] = 2; // transaction 2; algorithm 0 and status 0 are the zeros around it
    udsEsp32TxFrame(Esp.get(), 0, 4, frame, sizeof(frame));
    PcapFrame(frame, sizeof(frame));
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        QuickAuthAt[MacKey(request + 10)] = std::chrono::steady_clock::now();
    }
    LogLine("quick authentication: answered %02X:%02X:%02X:%02X:%02X:%02X", request[10], request[11], request[12], request[13],
            request[14], request[15]);
}

void ESP32MP::OnTx(const UDSEsp32NifiTx* tx)
{
    // The board's report on the CMD RecvReplies waits for.
    if (tx->kind != UDS_ESP32_NIFI_TX_CMD) return;
    std::lock_guard<std::mutex> lock(QueueLock);
    if (AwaitingReplies && tx->seq == CmdSeq)
    {
        CmdReported = true;
        LastCmdBoardHeard = tx->replyUs != 0;
    }
    else if (AwaitingReplies)
        LogLine("board reported CMD %u while CMD %u is awaited", tx->seq, CmdSeq);
}

void ESP32MP::OnStatus(u8 type, s32 result)
{
    if (result == 0) return;
    if (type == UDS_ESP32_CMD_NIFI_CMD)
    {
        // The board's CMD queue was full: this CMD never went out, so there is nothing to wait for.
        std::lock_guard<std::mutex> lock(QueueLock);
        CmdsRefused++;
        if (AwaitingReplies) CmdReported = true;
        LogLine("board refused CMD %u (its queue is full)", CmdSeq);
        return;
    }
    Log(LogLevel::Warn, "ESP32 NiFi: the board refused command 0x%02X (%d)\n", type, (int)result);
}

}
