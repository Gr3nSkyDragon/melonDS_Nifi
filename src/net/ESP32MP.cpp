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
#include <algorithm>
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
void BeaconTrampoline(void* context, const UDSEsp32NifiBeacon* beacon) { static_cast<ESP32MP*>(context)->OnBeacon(beacon); }
void StatusTrampoline(void* context, uint8_t type, int32_t result) { static_cast<ESP32MP*>(context)->OnStatus(type, result); }
void TxDoneTrampoline(void* context, bool acked, const uint8_t* frame, size_t copied, size_t length)
{
    (void)length;
    static_cast<ESP32MP*>(context)->OnTxDone(acked, frame, copied);
}
void LogTrampoline(void* context, const char* text, size_t length)
{
    Log(LogLevel::Debug, "esp32: %.*s\n", (int)length, text);
    if (context) static_cast<ESP32MP*>(context)->OnBoardLog(text, length);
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
    AckModeFromEnv = ack && *ack;
    AckDelayFromEnv = std::getenv("MELONDS_NIFI_ACK_DELAY") && *std::getenv("MELONDS_NIFI_ACK_DELAY");
    if (ack && std::strcmp(ack, "optimistic") == 0) AckMode = UDS_ESP32_NIFI_ACK_FIXED | UDS_ESP32_NIFI_ACK_OPTIMISTIC;
    else if (ack && std::strcmp(ack, "pessimistic") == 0) AckMode = UDS_ESP32_NIFI_ACK_FIXED;
    else AckMode = UDS_ESP32_NIFI_ACK_REPLY; // the true bitmask, once the reply has been heard
    AckDelayUs = (u16)EnvInt("MELONDS_NIFI_ACK_DELAY", AckMode == UDS_ESP32_NIFI_ACK_REPLY ? 2000 : 150);
    ReplyTimeoutMs = EnvInt("MELONDS_NIFI_REPLY_TIMEOUT", 30);
    const char* count = std::getenv("MELONDS_NIFI_ACK_COUNT");
    if (count && std::strcmp(count, "melonds") == 0) AckCountFromMelonDS = true;
    else if (count && *count) AckCount = (u16)std::strtoul(count, nullptr, 0);
    QuickAuth = EnvInt("MELONDS_NIFI_QUICK_AUTH", 1) != 0;
    QuickAssoc = EnvInt("MELONDS_NIFI_QUICK_ASSOC", -1);
    BeaconPace = EnvInt("MELONDS_NIFI_BEACON_PACE", -1);
    TsfSetting = EnvInt("MELONDS_NIFI_TSF", -1);
    TsfCmd = EnvInt("MELONDS_NIFI_TSF_CMD", 0) != 0;
    TsfCounter = (u8)(EnvInt("MELONDS_NIFI_TSF_COUNTER", 0) & 3);
    EarlyAckOptIn = EnvInt("MELONDS_NIFI_EARLY_ACK", 0) != 0;
    AssocQuietOptIn = EnvInt("MELONDS_NIFI_ASSOC_QUIET", 0) != 0;
    if (EnvInt("MELONDS_NIFI_LONG_PREAMBLE", 0)) RadioOptions |= UDS_ESP32_NIFI_RADIO_LONG_PREAMBLE;
    if (EnvInt("MELONDS_NIFI_11B", 0)) RadioOptions |= UDS_ESP32_NIFI_RADIO_11B_ONLY;
    if (EnvInt("MELONDS_NIFI_NO_11B", 0)) RadioOptions |= 0x08; // UDS_NIFI_RADIO_NO_11B: the slot-time experiment
    if (EnvInt("MELONDS_NIFI_DURATION_PROBE", 0)) RadioOptions |= 0x80; // UDS_NIFI_RADIO_PROBE: the board's duration probe
    const int dbm = EnvInt("MELONDS_NIFI_TX_POWER", 0); // 2..21 dBm
    if (dbm > 0) MaxTxPower = (u8)(std::min(std::max(dbm, 2), 21) * 4);
    const int channel = EnvInt("MELONDS_NIFI_CHANNEL", 0);
    if (channel >= 1 && channel <= 13) ChannelOverride = (u8)channel;
    CmdGapUs = std::max(0, EnvInt("MELONDS_NIFI_CMD_GAP", 0));
    ReplyTimeUs = std::min(std::max(0, EnvInt("MELONDS_NIFI_REPLY_TIME", 0)), 0xFFFF);
    Stage2EarlyAck = EnvInt("MELONDS_NIFI_STAGE2_EARLY_ACK", 0) != 0;
    Stage2AckWithCmd = EnvInt("MELONDS_NIFI_STAGE2_ACK_WITH_CMD", 0) != 0;
    PpduVariant = EnvInt("MELONDS_NIFI_PPDU_VARIANT", 0) & 7;
    if (PpduVariant) RadioOptions |= (u8)(PpduVariant << 4);
    Stage2Ppdu = EnvInt("MELONDS_NIFI_STAGE2_PPDU", 0) != 0;
    Stage2AckDelayUs = EnvInt("MELONDS_NIFI_STAGE2_ACK_DELAY", -1);
    Stage2ReplyTimeUs = std::min(EnvInt("MELONDS_NIFI_STAGE2_REPLY_TIME", -1), 0xFFFF);
    if (const char* d = std::getenv("MELONDS_NIFI_STAGE2_CMD_DURATION"); d && *d)
        Stage2CmdDuration = (int)std::min(std::strtoul(d, nullptr, 0), 0x7FFFul);
    if (const char* s2count = std::getenv("MELONDS_NIFI_STAGE2_ACK_COUNT"); s2count && *s2count)
        Stage2AckCount = (int)std::min(std::strtoul(s2count, nullptr, 0), 0xFFFFul);
    Stage2Decoy = EnvInt("MELONDS_NIFI_STAGE2_DECOY", 0) != 0;
    Stage2No11b = EnvInt("MELONDS_NIFI_STAGE2_NO_11B", 0) != 0;
    BaseRadioOptions = RadioOptions;
    Stage2Vtsf = EnvInt("MELONDS_NIFI_STAGE2_VTSF", 0) != 0;
    Stage2ReplyGapUs = std::max(0, EnvInt("MELONDS_NIFI_STAGE2_REPLY_GAP", 0));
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
    handlers.nifiBeacon = BeaconTrampoline;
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
    LogLine("board ready, firmware %u.%u; ACK mode %02X, delay %u us, count %s%04X; reply timeout %d ms; quick authentication %s; "
            "quick association %s",
            Esp->info.major, Esp->info.minor, AckMode, AckDelayUs, AckCountFromMelonDS ? "melonDS's, first " : "", AckCount,
            ReplyTimeoutMs, QuickAuth ? "on" : "off",
            QuickAssoc == 0 ? "off" : QuickAssoc > 0 ? "every host" : "Download Play hosts");
    LogLine("TSF mode: %s", !udsEsp32HasNifiTsf(Esp.get()) ? "not in this board's firmware"
                             : TsfSetting == 0             ? "off (MELONDS_NIFI_TSF=0)"
                             : TsfSetting > 0              ? "every host but Download Play's"
                                                           : "Gen 5 hosts");
    LogLine("bridge beacon clock: %s", BeaconPace == 0 ? "off" : BeaconPace > 0 ? "every host" : "Download Play hosts");
    if (Stage2No11b)
        LogLine("Download Station only: the board's radio without 802.11b once the client answers (MELONDS_NIFI_STAGE2_NO_11B)");
    if (Stage2Decoy)
        LogLine("Download Station only: the board's radio on a twin address after the download, so it ACKs no replies "
                "(MELONDS_NIFI_STAGE2_DECOY)");
    if (Stage2EarlyAck)
        LogLine("Download Station only: early MP ACK, %s (MELONDS_NIFI_STAGE2_EARLY_ACK / _ACK_DELAY)",
                Stage2AckDelayUs >= 0 ? (std::to_string(Stage2AckDelayUs) + " us after the CMD").c_str() : "the early ACK's own delay");
    if (PpduVariant || Stage2Ppdu)
        LogLine("CMD duration experiment: board variant %d, %s (MELONDS_NIFI_PPDU_VARIANT / MELONDS_NIFI_STAGE2_PPDU)", PpduVariant,
                Stage2Ppdu ? "on the Download Station's CMDs" : "on no CMD");
    if (Stage2AckWithCmd)
        LogLine("Download Station only: each MP ACK handed to the radio with its CMD (MELONDS_NIFI_STAGE2_ACK_WITH_CMD; needs the "
                "firmware with UDS_NIFI_ACK_WITH_CMD)");
    if (Stage2ReplyGapUs)
        LogLine("Download Station only: a CMD at least %d us after the last reply (MELONDS_NIFI_STAGE2_REPLY_GAP)", Stage2ReplyGapUs);
    if (Stage2Vtsf) LogLine("Download Station only: beacon vtsf moved onto the bridge clock's TSF (MELONDS_NIFI_STAGE2_VTSF)");
    if (Stage2AckCount >= 0) LogLine("Download Station only: MP ACK count %04X (MELONDS_NIFI_STAGE2_ACK_COUNT)", Stage2AckCount);
    if (Stage2CmdDuration >= 0)
        LogLine("Download Station only: CMD duration field %04X on the air (MELONDS_NIFI_STAGE2_CMD_DURATION)", Stage2CmdDuration);
    if (Stage2ReplyTimeUs >= 0)
        LogLine("Download Station only: CMD reply time %s (MELONDS_NIFI_STAGE2_REPLY_TIME)",
                Stage2ReplyTimeUs ? (std::to_string(Stage2ReplyTimeUs) + " us at least").c_str() : "as melonDS sends it");
    if (ReplyTimeUs) LogLine("CMD reply time: at least %d us on the air (MELONDS_NIFI_REPLY_TIME)", ReplyTimeUs);
    if (CmdGapUs) LogLine("CMD spacing: at least %d us between CMDs (MELONDS_NIFI_CMD_GAP)", CmdGapUs);
    if (ChannelOverride) LogLine("channel override: the board hosts on channel %u (MELONDS_NIFI_CHANNEL)", ChannelOverride);
    LogLine("board radio as host: %s preamble, %s, %s", (RadioOptions & UDS_ESP32_NIFI_RADIO_LONG_PREAMBLE) ? "long" : "short",
            (RadioOptions & UDS_ESP32_NIFI_RADIO_11B_ONLY) ? "802.11b only" : (RadioOptions & 0x08) ? "802.11g/n (no b)" : "802.11b/g",
            MaxTxPower ? (std::to_string(MaxTxPower / 4) + " dBm cap").c_str() : "full power");
    Reader = std::thread([this] { ReaderLoop(); });
    Pacer = std::thread([this] { PacerLoop(); });
    return true;
}

void ESP32MP::Close()
{
    Running = false;
    PaceCv.notify_all();
    if (Reader.joinable()) Reader.join();
    if (Pacer.joinable()) Pacer.join();
    if (ClockTicks)
        LogLine("bridge beacon clock: %llu beacons sent, %u from melonDS, %u repeats, %u slots skipped after associations",
                (unsigned long long)ClockTicks, BeaconsFromMelonDS, BeaconRepeats, BeaconsSkipped);
    {
        std::lock_guard<std::mutex> lock(PaceLock);
        BeaconQueue.clear();
        LastSentBeacon.mpdu.clear();
        ClockRunning = false;
        PacingThisHost = false;
        ClockTicks = 0;
        BeaconsFromMelonDS = BeaconRepeats = BeaconsSkipped = 0;
    }
    if (Esp)
    {
        std::lock_guard<std::mutex> lock(PortLock);
        if (Ready) udsEsp32Stop(Esp.get());
        udsEsp32Close(Esp.get());
        Esp.reset();
    }
    Ready = false;
    Hosting = false;
    TsfHost = false;
    TsfTemplate.clear();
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
    // melonDS went quiet (it is scanning, or its host closed): the board's beacons stop with it.
    if (Esp && Ready && !TsfTemplate.empty() &&
        std::chrono::steady_clock::now() - LastBeaconAt > std::chrono::microseconds((u64)BeaconTu * 1024 * 2 + 100000))
        ClearTsfTemplate("melonDS stopped beaconing");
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
        if (CmdGapUs)
            LogLine("  CMD spacing: %u CMDs held, %.2f ms on average", CmdsHeld, CmdsHeld ? CmdHeldMsTotal / CmdsHeld : 0.0);
        CmdsHeld = 0;
        CmdHeldMsTotal = 0;
        {
            std::lock_guard<std::mutex> qlock(QueueLock);
            if (!ReplyDurations.empty())
            {
                std::string line;
                for (const auto& d : ReplyDurations) line += " " + std::to_string(d.first) + "x" + std::to_string(d.second);
                LogLine("  reply durations (us x count):%s", line.c_str());
                ReplyDurations.clear();
            }
        }
        if (MelonAcks)
            LogLine("  melonDS's own ACKs: %u, %u saying a client failed (mask %04X)", MelonAcks, MelonAcksFailed, MelonFailMasks);
        MelonAcks = MelonAcksFailed = 0;
        MelonFailMasks = 0;
        if (Stage2ReplyGapUs && Stage2Held)
            LogLine("  Download Station reply gap: %u CMDs held, %.2f ms on average", Stage2Held, Stage2HeldMs / Stage2Held);
        Stage2Held = 0;
        Stage2HeldMs = 0;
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

bool ESP32MP::WantsTsf(const u8* mpdu, int length) const
{
    if (TsfSetting == 0 || !udsEsp32HasNifiTsf(Esp.get())) return false;
    for (int at = 36; at + 2 <= length && at + 2 + mpdu[at + 1] <= length; at += 2 + mpdu[at + 1])
    {
        const u8* e = mpdu + at + 2;
        if (mpdu[at] != 0xDD || mpdu[at + 1] < 24 || e[0] != 0x00 || e[1] != 0x09 || e[2] != 0xBF || e[3] != 0x00) continue;
        if (e[19] == 0x0B) return false; // Download Play keeps the bridge's own clock, which it has downloaded with
        return TsfSetting > 0 || (e[12] | (e[13] << 8) | (e[14] << 16) | ((u32)e[15] << 24)) == 0x1380;
    }
    return false;
}

void ESP32MP::ClearTsfTemplate(const char* why)
{
    // Under PortLock.
    if (TsfTemplate.empty()) return;
    static const u8 kNone = 0;
    udsEsp32SetBeacon(Esp.get(), &kNone, 0);
    TsfTemplate.clear();
    LogLine("TSF mode: the board's beacons stopped (%s)", why);
}

void ESP32MP::OnBeacon(const UDSEsp32NifiBeacon* b)
{
    // Under PortLock (inside udsEsp32Poll). The pcap gets the template with the TSF and sequence number the board gave it.
    std::vector<u8> sent = TsfTemplate;
    if (sent.size() >= 36)
    {
        for (int i = 0; i < 8; i++) sent[24 + i] = (u8)(b->tsf >> (8 * i));
        sent[22] = (u8)(b->seq << 4);
        sent[23] = (u8)(b->seq >> 4);
        PcapFrame(sent.data(), sent.size());
    }
    if (++TsfBeacons <= 5 || TsfBeacons % 100 == 0 || (b->flags & 2))
        LogLine("board beacon %u: counter %u at %llu (%+lld us from its TBTT%s); counters %u %u %u %u", b->seq, b->counter,
                (unsigned long long)b->tsf, (long long)(b->tsf - b->target), (b->flags & 2) ? ", after a skipped slot" : "",
                b->counters[0], b->counters[1], b->counters[2], b->counters[3]);
}

void ESP32MP::StartHost(u8 channel, const u8* mac, u16 beaconTu, bool tsf)
{
    // Under PortLock.
    if (tsf ? !udsEsp32NifiHostTsf(Esp.get(), AirChannel(channel), HostFlags, mac, beaconTu, RadioOptions, MaxTxPower, TsfCounter, 0)
            : !udsEsp32NifiHost(Esp.get(), AirChannel(channel), HostFlags, mac, beaconTu, RadioOptions, MaxTxPower))
        return;
    TsfHost = tsf;
    TsfTemplate.clear();
    TsfBeacons = 0;
    Hosting = true;
    Channel = channel;
    BeaconTu = beaconTu;
    std::memcpy(HostMac, mac, 6);
    LastBeacon.clear();
    {
        // A new host: its beacons decide again whether the bridge's clock sends them.
        std::lock_guard<std::mutex> lock(PaceLock);
        PacingThisHost = false;
        ClockRunning = false;
        BeaconQueue.clear();
        LastSentBeacon.mpdu.clear();
    }
    Log(LogLevel::Info, "ESP32 NiFi: hosting as %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU\n", mac[0], mac[1],
        mac[2], mac[3], mac[4], mac[5], AirChannel(channel), beaconTu);
    LogLine("hosting as %02X:%02X:%02X:%02X:%02X:%02X on channel %u%s, beacon every %u TU%s", mac[0], mac[1], mac[2], mac[3], mac[4],
            mac[5], AirChannel(channel), ChannelOverride ? " (override)" : "", beaconTu,
            (HostFlags & UDS_ESP32_NIFI_HOST_DECOY) ? ", radio on a twin address (no 802.11 ACKs)" : "");
    if (ChannelOverride) LogLine("  melonDS's own channel: %u", channel);
    if (tsf)
        LogLine("TSF mode: the board sends the beacons on its radio's TSF counter %u%s", TsfCounter,
                TsfCmd ? ", and holds each CMD for its vblank (MELONDS_NIFI_TSF_CMD=1)" : "");
}

int ESP32MP::SendPacket(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!Ready || !ParseFrame(data, len, f)) return 0;
    const u16 fc = f.mpdu[0] | (f.mpdu[1] << 8);
    std::vector<u8> retuned;
    if (ChannelOverride && ((fc & 0x00FC) == 0x0080 || (fc & 0x00FC) == 0x0050) && f.length >= 36)
    {
        // The DS Parameter Set element (tag 3) of a beacon or probe response: the channel the board is really on.
        retuned.assign(f.mpdu, f.mpdu + f.length);
        for (int i = 36; i + 2 <= f.length && i + 2 + retuned[i + 1] <= f.length; i += 2 + retuned[i + 1])
            if (retuned[i] == 3 && retuned[i + 1] == 1) retuned[i + 2] = ChannelOverride;
        f.mpdu = retuned.data();
    }
    std::lock_guard<std::mutex> lock(PortLock);
    if ((fc & 0x00FC) == 0x0080 && f.length >= 36)
    {
        // A beacon: sent as it comes, not as a template on the board's timer. A DS in the Union Room hosts in bursts (six beacons,
        // about 0.3 s) between scans of the other channels, with a beacon that changes every time; a board beaconing on its own
        // advertised the room while melonDS was elsewhere, and the retail DS's joins then went unanswered. The board follows the
        // emulated DS's address (a restart of its host mode) and channel (a channel switch only).
        const u16 tu = f.mpdu[32] | (f.mpdu[33] << 8);
        // In TSF mode the board takes a new beacon interval from the template itself: a restart would set its radio's clock back.
        const bool tsf = WantsTsf(f.mpdu, f.length);
        if (!Hosting || !MacEqual(f.mpdu + 10, HostMac) || tsf != TsfHost)
        {
            HostFlags = 0; // a new host: the plain host mode again
            StartHost(f.channel, f.mpdu + 10, tu, tsf);
            static const u8 kNone = 0;
            udsEsp32SetBeacon(Esp.get(), &kNone, 0); // no template: the board sends no beacon of its own
        }
        else if (f.channel != Channel)
        {
            // Off the old channel first: the last beacon there would otherwise follow melonDS to the new one.
            ClearTsfTemplate("melonDS changed channel");
            if (AirChannel(f.channel) != AirChannel(Channel)) udsEsp32SetChannel(Esp.get(), AirChannel(f.channel));
            LogLine("channel %u -> %u", Channel, f.channel);
            Channel = f.channel;
        }
        if (TsfHost)
        {
            // The board's template from now on; OnBeacon records each one it sends.
            if (tu != BeaconTu) LogLine("beacon interval %u -> %u TU", BeaconTu, tu);
            BeaconTu = tu;
            TsfTemplate.assign(f.mpdu, f.mpdu + f.length);
            udsEsp32SetBeacon(Esp.get(), f.mpdu, f.length);
        }
        else if (!PaceBeacon(f.mpdu, f.length, f.rate == 0x14 ? 4 : 2))
        {
            udsEsp32TxFrame(Esp.get(), 0, f.rate == 0x14 ? 4 : 2, f.mpdu, f.length);
            PcapFrame(f.mpdu, f.length);
        }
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
            const u64 client = it->first;
            QuickAuthAt.erase(it);
            LogLine("melonDS's authentication response (status %u) dropped: answered %.1f ms earlier", f.mpdu[28] | (f.mpdu[29] << 8), ms);
            auto held = HeldAssoc.find(client);
            if (held != HeldAssoc.end())
                held->second.releaseAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
            return len;
        }
    }
    if ((fc & 0x00FC) == 0x0010 && f.length >= 30)
    {
        // An association response: the client's AID, for its replies.
        const u16 aid = (f.mpdu[28] | (f.mpdu[29] << 8)) & 0x3FFF;
        std::lock_guard<std::mutex> qlock(QueueLock);
        auto quick = QuickAssocAt.find(MacKey(f.mpdu + 4));
        if (quick != QuickAssocAt.end() && std::chrono::steady_clock::now() - quick->second.first < std::chrono::seconds(2))
        {
            // melonDS's own answer to an association the bridge has answered already (QuickAssoc): not sent again.
            const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - quick->second.first).count();
            const u16 given = quick->second.second;
            const u16 status = f.mpdu[26] | (f.mpdu[27] << 8);
            QuickAssocAt.erase(quick);
            LogLine("melonDS's association response (status %u, AID %u) dropped: answered %.1f ms earlier with AID %u%s", status, aid,
                    ms, given, (status != 0 || aid != given) ? " -- MISMATCH: the DS and melonDS disagree" : "");
            if (aid >= 1 && aid <= 15) ClientAid[MacKey(f.mpdu + 4)] = aid;
            return len;
        }
        if (aid >= 1 && aid <= 15) ClientAid[MacKey(f.mpdu + 4)] = aid;
        if (aid >= 1 && aid <= 15) ClientJoined(MacKey(f.mpdu + 4), f.mpdu + 4);
    }
    if ((fc & 0x00FC) == 0x0010) NoteAssociation();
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
    const auto now = std::chrono::steady_clock::now();
    for (auto it = HeldAssoc.begin(); it != HeldAssoc.end();)
    {
        if (now >= it->second.releaseAt || now - it->second.heldAt > std::chrono::seconds(1))
        {
            LogLine("association request released to melonDS after %.1f ms",
                    std::chrono::duration<double, std::milli>(now - it->second.heldAt).count());
            Packets.push_front(std::move(it->second.packet));
            it = HeldAssoc.erase(it);
        }
        else
            ++it;
    }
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
    // Opt-in only (MELONDS_NIFI_EARLY_ACK=1): the 14:44 run with it on never got past authentication.
    bool earlyAck = EarlyAckOptIn && !AckModeFromEnv && PacingThisHost && f.length >= 28;
    bool stage2Ack = false;
    bool stage2 = false;
    if (Stage2ReplyGapUs && Stage2Now)
    {
        // Held until Stage2ReplyGapUs after the last reply (see Stage2ReplyGapUs). Spun, as below.
        std::chrono::steady_clock::time_point last;
        {
            std::lock_guard<std::mutex> qlock(QueueLock);
            last = LastReplyAt;
        }
        const auto due = last + std::chrono::microseconds(Stage2ReplyGapUs);
        auto now = std::chrono::steady_clock::now();
        if (now < due)
        {
            const auto start = now;
            while ((now = std::chrono::steady_clock::now()) < due) std::this_thread::yield();
            Stage2Held++;
            Stage2HeldMs += std::chrono::duration<double, std::milli>(now - start).count();
        }
    }
    if (CmdGapUs)
    {
        // Held until CmdGapUs after the previous CMD went to the board. Spun, not slept: a Windows sleep is a millisecond or more.
        const auto due = LastCmdOut + std::chrono::microseconds(CmdGapUs);
        auto now = std::chrono::steady_clock::now();
        if (now < due)
        {
            const auto start = now;
            while ((now = std::chrono::steady_clock::now()) < due) std::this_thread::yield();
            CmdsHeld++;
            CmdHeldMsTotal += std::chrono::duration<double, std::milli>(now - start).count();
        }
    }
    {
        std::lock_guard<std::mutex> qlock(QueueLock);
        for (auto& r : Replies) r.clear();
        ReplyMask = 0;
        AwaitingReplies = true;
        CmdSeq = (u16)((f.mpdu[22] | (f.mpdu[23] << 8)) >> 4);
        CmdReported = false;
        CmdSentAt = std::chrono::steady_clock::now();
        // The Download Station's early ACK: its sessions only (Stage2Session), Download Play's stay on the default ACK.
        stage2 = Stage2Session;
        stage2Ack = !earlyAck && (Stage2EarlyAck || Stage2AckWithCmd) && Stage2Session && !AckModeFromEnv && f.length >= 28;
        earlyAck = earlyAck || stage2Ack;
        EarlyAckThisCmd = earlyAck;
    }
    u8 mode = AckMode;
    u16 delay = AckDelayUs;
    if (earlyAck)
    {
        // A Download Play host: the ACK right after the reply slots (DownloadPlayAck), as a real station sends it.
        u16 clients = 0;
        const u16 mask = f.mpdu[26] | (f.mpdu[27] << 8);
        for (int b = 1; b < 16; b++) clients += (mask >> b) & 1;
        mode = UDS_ESP32_NIFI_ACK_FIXED | UDS_ESP32_NIFI_ACK_OPTIMISTIC;
        if (!AckDelayFromEnv) delay = (u16)((f.mpdu[24] | (f.mpdu[25] << 8)) * (clients ? clients : 1) + 20);
        if (stage2Ack && Stage2AckDelayUs >= 0) delay = (u16)Stage2AckDelayUs;
        if (stage2Ack && Stage2AckWithCmd)
        {
            mode |= UDS_ESP32_NIFI_ACK_WITH_CMD;
            delay = 0;
        }
        if (stage2Ack && !LoggedStage2Ack)
        {
            LoggedStage2Ack = true;
            LogLine("Download Station: each MP ACK %u us after its CMD, every client reported heard", delay);
        }
        if (!stage2Ack && !LoggedDownloadPlayAck)
        {
            LoggedDownloadPlayAck = true;
            LogLine("Download Play host: each MP ACK %u us after its CMD, every client reported heard (MELONDS_NIFI_ACK sets the mode)",
                    delay);
        }
    }
    std::lock_guard<std::mutex> lock(PortLock);
    std::vector<u8> widened;
    const int replyTime = (stage2 && Stage2ReplyTimeUs >= 0) ? Stage2ReplyTimeUs : ReplyTimeUs;
    if (replyTime && f.length >= 28 && (f.mpdu[24] | (f.mpdu[25] << 8)) < replyTime)
    {
        // The reply window, as the DS sizes it from the reply time: see ReplyTimeUs. melonDS's own frame is left as it is.
        widened.assign(f.mpdu, f.mpdu + f.length);
        if (!LoggedReplyTime)
        {
            LoggedReplyTime = true;
            LogLine("CMD reply time %u us raised to %d us on the air", widened[24] | (widened[25] << 8), replyTime);
        }
        widened[24] = (u8)replyTime;
        widened[25] = (u8)(replyTime >> 8);
        f.mpdu = widened.data();
    }
    if (stage2 && Stage2CmdDuration >= 0 && f.length >= 24)
    {
        if (widened.empty())
        {
            widened.assign(f.mpdu, f.mpdu + f.length);
            f.mpdu = widened.data();
        }
        widened[2] = (u8)Stage2CmdDuration;
        widened[3] = (u8)(Stage2CmdDuration >> 8);
    }
    LastCmdOut = std::chrono::steady_clock::now();
    const u16 count = (stage2 && Stage2AckCount >= 0) ? (u16)Stage2AckCount : AckCount;
    if (stage2 && Stage2Ppdu) mode |= 0x20; // UDS_NIFI_ACK_PPDU
    if (TsfHost && TsfCmd) mode |= UDS_ESP32_NIFI_ACK_AT_VBLANK;
    udsEsp32NifiCmd(Esp.get(), mode, delay, count, f.mpdu, f.length);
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
    if (!ParseFrame(data, len, f) || f.length < 28) return len;
    if (AckCountFromMelonDS) AckCount = f.mpdu[24] | (f.mpdu[25] << 8);
    const u16 fail = f.mpdu[26] | (f.mpdu[27] << 8);
    MelonAcks++;
    if (fail)
    {
        MelonAcksFailed++;
        MelonFailMasks |= fail;
    }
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
    {
        // An early ACK (EarlyAckThisCmd) goes, and the CMD is reported, before the board has heard the reply: wait a little
        // longer for one that is on its way (LateReplyGraceUs), as OnRx still takes it.
        bool wait;
        {
            std::lock_guard<std::mutex> qlock(QueueLock);
            wait = reported && EarlyAckThisCmd && !(ReplyMask & aidmask);
        }
        const auto grace = std::chrono::steady_clock::now() + std::chrono::microseconds(LateReplyGraceUs);
        while (wait && std::chrono::steady_clock::now() < grace)
        {
            PollBoard();
            std::lock_guard<std::mutex> qlock(QueueLock);
            if (ReplyMask & aidmask) break;
        }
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
    EarlyAckThisCmd = false;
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
    packet[9] = ChannelOverride ? Channel : rx->channel; // with the override, as if on melonDS's own channel
    const u16 framelen = (u16)(packet.size() - 12);
    packet[10] = (u8)framelen;
    packet[11] = (u8)(framelen >> 8);
    std::memcpy(packet.data() + 12, m, withFcs);
    PcapFrame(m, mpduLength);

    // Stage2Decoy: a join or a leave puts the plain host mode back (the join needs its 802.11 ACKs); otherwise a Download Station
    // session's first reply switches to the twin address. Under PortLock, as below.
    if ((Stage2Decoy || Stage2No11b) && Hosting)
    {
        const u8 st = m[0] & 0xFC;
        const bool joinOrLeave = mpduLength >= 24 && (st == 0xB0 || st == 0xC0 || st == 0xA0 || st == 0x00) && MacEqual(m + 4, HostMac);
        bool pending;
        {
            std::lock_guard<std::mutex> qlock(QueueLock);
            pending = DecoyPending;
            DecoyPending = false;
        }
        u8 mac[6];
        std::memcpy(mac, HostMac, 6);
        if (Stage2Switched && joinOrLeave)
        {
            HostFlags = 0;
            RadioOptions = BaseRadioOptions;
            Stage2Switched = false;
            LogLine("fc %02X from the client: plain host mode again", m[0]);
            StartHost(Channel, mac, BeaconTu);
        }
        else if (pending && !Stage2Switched)
        {
            if (Stage2Decoy) HostFlags = UDS_ESP32_NIFI_HOST_DECOY;
            if (Stage2No11b) RadioOptions = (u8)(BaseRadioOptions | 0x08); // UDS_NIFI_RADIO_NO_11B
            Stage2Switched = true;
            LogLine("Download Station session answering: host mode restarted%s%s", Stage2Decoy ? " on the twin address" : "",
                    Stage2No11b ? " without 802.11b" : "");
            StartHost(Channel, mac, BeaconTu);
        }
    }
    // An open-system authentication request to the emulated host: answered from here at once (QuickAuth). Under PortLock (this
    // runs inside udsEsp32Poll), so the board can be written to directly.
    if (QuickAuth && Hosting && mpduLength >= 30 && (m[0] & 0xFC) == 0xB0 && MacEqual(m + 4, HostMac) && (m[24] | (m[25] << 8)) == 0 &&
        (m[26] | (m[27] << 8)) == 1)
        QuickAuthenticate(m);
    // An association request to the emulated host: answered from here at once too (QuickAssoc).
    if ((QuickAssoc > 0 || (QuickAssoc < 0 && PacingThisHost)) && Hosting && mpduLength >= 24 && (m[0] & 0xFC) == 0x00 &&
        MacEqual(m + 4, HostMac))
        QuickAssociate(m);

    std::lock_guard<std::mutex> lock(QueueLock);
    if (((m[0] >> 2) & 3) == 2 && MacEqual(m + 16, kMpReply))
    {
        // A client's reply to the CMD just sent: only until the board has reported that CMD (a later one came too late for its
        // ACK, which told the DS it was missed, and must not be taken for the next CMD's).
        if (!Hosting || !MacEqual(m + 4, HostMac)) return;
        if (!AwaitingReplies || (CmdReported && !EarlyAckThisCmd))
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
        SessionReplies[MacKey(m + 10)]++;
        ReplyDurations[(u16)(m[2] | (m[3] << 8))]++;
        LastReplyAt = std::chrono::steady_clock::now();
        if ((Stage2Decoy || Stage2No11b) && Stage2Session && !Stage2Switched) DecoyPending = true;
        return;
    }
    if (MacEqual(m + 4, kMpCmd) || MacEqual(m + 4, kMpAck)) return; // another host's
    FramesIn++;
    const u16 fc = m[0] | (m[1] << 8);
    if ((fc & 0x00FC) != 0x0080 || MacEqual(m + 10, HostMac)) // other rooms' beacons: in the pcap only
        LogLine("in: fc %04X from %02X:%02X:%02X:%02X:%02X:%02X to %02X:%02X:%02X:%02X:%02X:%02X, %zu B, rssi %d", fc, m[10], m[11],
                m[12], m[13], m[14], m[15], m[4], m[5], m[6], m[7], m[8], m[9], mpduLength, rx->rssi);
    const auto authed = QuickAuthAt.find(MacKey(m + 10));
    if ((fc & 0x00FC) == 0x0000 && MacEqual(m + 4, HostMac) && authed != QuickAuthAt.end() &&
        std::chrono::steady_clock::now() - authed->second < std::chrono::seconds(2))
    {
        // An association request before melonDS has answered this client's authentication: held (see HeldAssoc).
        HeldFrame& held = HeldAssoc[MacKey(m + 10)];
        held.heldAt = std::chrono::steady_clock::now();
        held.releaseAt = std::chrono::steady_clock::time_point::max();
        held.packet = std::move(packet);
        LogLine("association request held until melonDS has answered the authentication");
        return;
    }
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

static bool IsDownloadPlayBeacon(const u8* mpdu, int length)
{
    // The Nintendo element (DD, 00 09 BF 00) with beacon type 0x0B, multiboot (GBATEK "DS Wifi Nintendo Beacons").
    int offset = 24 + 12;
    while (offset + 2 <= length)
    {
        const u8 tag = mpdu[offset], len = mpdu[offset + 1];
        const u8* v = mpdu + offset + 2;
        if (offset + 2 + len > length) return false;
        if (tag == 0xDD && len >= 24 && v[0] == 0x00 && v[1] == 0x09 && v[2] == 0xBF && v[3] == 0x00) return v[19] == 0x0B;
        offset += 2 + len;
    }
    return false;
}

bool ESP32MP::PaceBeacon(const u8* mpdu, int length, u8 rate)
{
    // Under PortLock, on the emulator's thread: hands the beacon's content to the bridge's clock (PacerLoop).
    if (BeaconPace == 0 || length < 36) return false;
    std::lock_guard<std::mutex> lock(PaceLock);
    if (BeaconPace < 0 && !PacingThisHost)
    {
        if (!IsDownloadPlayBeacon(mpdu, length)) return false;
        PacingThisHost = true;
    }
    const auto now = std::chrono::steady_clock::now();
    if (!ClockRunning)
    {
        // Started from this beacon: its TSF (a TBTT less ~0.9 ms, as melonDS keeps it) and interval.
        u64 tsf = 0;
        for (int i = 0; i < 8; i++) tsf |= (u64)mpdu[24 + i] << (8 * i);
        const u16 tu = mpdu[32] | (mpdu[33] << 8);
        ClockIntervalUs = (u32)(tu ? tu : 200) * 1024;
        ClockTsf0 = tsf;
        ClockStart = now + std::chrono::milliseconds(ClockLeadMs);
        ClockSlot = 0;
        ClockRunning = true;
        BeaconQueue.clear();
        LogLine("bridge beacon clock: started, every %u TU, for this Download Play host (MELONDS_NIFI_BEACON_PACE=0 turns it off)", tu);
    }
    LatestBeaconAt = now;
    BeaconsFromMelonDS++;
    if (BeaconQueue.size() >= 2) BeaconQueue.pop_front();
    BeaconQueue.push_back({rate, std::vector<u8>(mpdu, mpdu + length)});
    PaceCv.notify_one();
    return true;
}

void ESP32MP::PacerLoop()
{
    // One beacon per interval on the bridge's clock: a timed wait to 2 ms before the slot (Windows' timers are coarse), then a
    // yield loop. The next queued content from melonDS, else the last again; its TSF set to the slot's.
    std::unique_lock<std::mutex> lock(PaceLock);
    while (Running)
    {
        if (!ClockRunning)
        {
            PaceCv.wait_for(lock, std::chrono::milliseconds(50));
            continue;
        }
        const auto due = ClockStart + std::chrono::microseconds((u64)ClockIntervalUs * ClockSlot);
        const auto now = std::chrono::steady_clock::now();
        if (now + std::chrono::milliseconds(2) < due)
        {
            PaceCv.wait_until(lock, due - std::chrono::milliseconds(2));
            continue;
        }
        if (now < due)
        {
            lock.unlock();
            while (std::chrono::steady_clock::now() < due) std::this_thread::yield();
            lock.lock();
            continue;
        }
        if (now - LatestBeaconAt > std::chrono::seconds(2))
        {
            // melonDS stopped beaconing (its host closed, or went to another channel for good): so does the clock.
            ClockRunning = false;
            BeaconQueue.clear();
            LastSentBeacon.mpdu.clear();
            LogLine("bridge beacon clock: stopped, no beacon from melonDS for 2 s");
            continue;
        }
        if (AssocQuietOptIn && now - LastAssocAt < std::chrono::milliseconds(AssocQuietMs))
        {
            // Just after an association response: this slot goes without a beacon (see AssocQuietMs).
            ClockSlot++;
            BeaconsSkipped++;
            LogLine("bridge beacon clock: slot skipped, %.1f ms after an association response",
                    std::chrono::duration<double, std::milli>(now - LastAssocAt).count());
            continue;
        }
        if (now - due > std::chrono::microseconds(ClockIntervalUs / 2))
        {
            // This thread was held up past half an interval: skip to the next slot rather than send late ones in a burst.
            const u64 behind = (u64)std::chrono::duration_cast<std::chrono::microseconds>(now - due).count() / ClockIntervalUs + 1;
            ClockSlot += behind;
            LogLine("bridge beacon clock: %llu slot(s) missed", (unsigned long long)behind);
            continue;
        }
        BeaconContent beacon;
        if (!BeaconQueue.empty())
        {
            beacon = std::move(BeaconQueue.front());
            BeaconQueue.pop_front();
            LastSentBeacon = beacon;
        }
        else
        {
            beacon = LastSentBeacon;
            BeaconRepeats++;
        }
        const u64 tsf = ClockTsf0 + (u64)ClockIntervalUs * ClockSlot;
        ClockSlot++;
        ClockTicks++;
        lock.unlock();
        if (beacon.mpdu.size() >= 36)
        {
            if (Stage2Vtsf && Stage2Now)
            {
                // melonDS's vtsf, kept as far before the clock's TSF as it was before melonDS's own TSF (see Stage2Vtsf).
                u64 own = 0;
                for (int i = 0; i < 8; i++) own |= (u64)beacon.mpdu[24 + i] << (8 * i);
                size_t at = 36;
                while (at + 2 <= beacon.mpdu.size())
                {
                    const u8 tag = beacon.mpdu[at], len = beacon.mpdu[at + 1];
                    if (at + 2 + len > beacon.mpdu.size()) break;
                    u8* e = beacon.mpdu.data() + at + 2;
                    if (tag == 0xDD && len >= 8 && e[0] == 0x00 && e[1] == 0x09 && e[2] == 0xBF)
                    {
                        const u16 vt = e[6] | (e[7] << 8);
                        if (vt)
                        {
                            const u16 before = (u16)((own >> 6) - vt);
                            const u16 moved = (u16)((tsf >> 6) - before);
                            e[6] = (u8)moved;
                            e[7] = (u8)(moved >> 8);
                            if (VtsfFixed++ == 0)
                                LogLine("beacon vtsf: %u -> %u (%.2f ms before the TSF, as melonDS had it)", vt, moved, before * 0.064);
                        }
                        break;
                    }
                    at += 2 + len;
                }
            }
            for (int i = 0; i < 8; i++) beacon.mpdu[24 + i] = (u8)(tsf >> (8 * i));
            {
                std::lock_guard<std::mutex> port(PortLock);
                if (Esp && Ready) udsEsp32TxFrame(Esp.get(), 0, beacon.rate, beacon.mpdu.data(), (int)beacon.mpdu.size());
            }
            PcapFrame(beacon.mpdu.data(), beacon.mpdu.size()); // the pcap has the send time and the sent TSF
        }
        lock.lock();
    }
}

void ESP32MP::OnBoardLog(const char* text, size_t length)
{
    while (length && (text[length - 1] == '\n' || text[length - 1] == '\r')) length--;
    LogLine("board: %.*s", (int)length, text);
}

void ESP32MP::ClientJoined(u64 client, const u8* mac)
{
    // Under QueueLock. The session that just ended: a download if it got kDownloadReplies replies.
    const auto now = std::chrono::steady_clock::now();
    const u32 previous = SessionReplies[client];
    if (previous >= kDownloadReplies) Downloaded[client] = now;
    SessionReplies[client] = 0;
    auto done = Downloaded.find(client);
    Stage2Session = done != Downloaded.end() && now - done->second < std::chrono::seconds(kStage2WindowS);
    Stage2Now = Stage2Session;
    LogLine("client %02X:%02X:%02X:%02X:%02X:%02X joined: %s (its previous session got %u replies)", mac[0], mac[1], mac[2], mac[3],
            mac[4], mac[5], Stage2Session ? "Download Station session" : "Download Play session", previous);
}

void ESP32MP::NoteAssociation()
{
    std::lock_guard<std::mutex> lock(PaceLock);
    LastAssocAt = std::chrono::steady_clock::now();
}

void ESP32MP::QuickAssociate(const u8* request)
{
    // What a DS host answers (a retail Download Station's in timed2.wmbcap, and melonDS's own): capability 0x0021, status 0,
    // the client's AID with the top two bits set, and the 1 and 2 Mbps rates. From the host's address, at 2 Mbps, as melonDS's.
    // The AID: the one this client has already, else the lowest free one.
    u16 aid = 0;
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        auto known = ClientAid.find(MacKey(request + 10));
        if (known != ClientAid.end())
            aid = known->second;
        else
            for (u16 a = 1; a <= 15 && !aid; a++)
            {
                bool used = false;
                for (const auto& c : ClientAid) used |= c.second == a;
                if (!used) aid = a;
            }
    }
    if (!aid) return; // full: melonDS answers
    u8 frame[34] = {};
    frame[0] = 0x10; // association response
    std::memcpy(frame + 4, request + 10, 6);
    std::memcpy(frame + 10, HostMac, 6);
    std::memcpy(frame + 16, HostMac, 6);
    const u16 sc = (u16)((MgmtSeq++ & 0x0FFF) << 4);
    frame[22] = (u8)sc;
    frame[23] = (u8)(sc >> 8);
    frame[24] = 0x21; // capability: ESS, short preamble
    frame[28] = (u8)aid;
    frame[29] = 0xC0;
    frame[30] = 0x01; // supported rates: 1 and 2 Mbps (basic)
    frame[31] = 0x02;
    frame[32] = 0x82;
    frame[33] = 0x84;
    NoteAssociation();
    udsEsp32TxFrame(Esp.get(), 0, 4, frame, sizeof(frame));
    PcapFrame(frame, sizeof(frame));
    // Sent once, as in the runs whose first join started (14:48, 16:55). Resending it (+4 and +16 ms, 17:32-17:42) gained
    // nothing; the joins were failing on the ACK count.
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        QuickAssocAt[MacKey(request + 10)] = {std::chrono::steady_clock::now(), aid};
        ClientAid[MacKey(request + 10)] = aid;
        ClientJoined(MacKey(request + 10), request + 10);
    }
    LogLine("quick association: answered %02X:%02X:%02X:%02X:%02X:%02X with AID %u", request[10], request[11], request[12],
            request[13], request[14], request[15], aid);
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
