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

#include "LdndMP.h"

#include <algorithm>
#include <cstdarg>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>

#include "Platform.h"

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
constexpr int kOpenRetryMs = 3000;
constexpr int kApRetryMs = 5000;
constexpr int kClientHoldMs = 300;
// A DS that answers no CMD at all: melonDS then stops waiting the whole reply timeout for each, which halved its speed. Every
// eighth still gets it, so that a slow adapter's replies are found again.
constexpr unsigned kDeafAfter = 30;
constexpr int kDeafWaitMs = 4;
constexpr u8 kFallbackChannels[2] = {7, 1};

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

double MsSince(std::chrono::steady_clock::time_point t)
{
    return std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t).count();
}

s64 NowMs()
{
    return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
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

u8 AirRate(u8 melonRate) { return melonRate == 0x14 ? 4 : 2; } // 500 kbps units

bool IsDownloadPlayBeacon(const u8* mpdu, int length)
{
    // The Nintendo element (DD, 00 09 BF 00) with beacon type 0x0B, multiboot (GBATEK "DS Wifi Nintendo Beacons").
    for (int at = 36; at + 2 <= length && at + 2 + mpdu[at + 1] <= length; at += 2 + mpdu[at + 1])
    {
        const u8* v = mpdu + at + 2;
        if (mpdu[at] == 0xDD && mpdu[at + 1] >= 24 && v[0] == 0x00 && v[1] == 0x09 && v[2] == 0xBF && v[3] == 0x00) return v[19] == 0x0B;
    }
    return false;
}

// The DS Parameter Set element (tag 3) of a beacon or probe response: the channel the adapter is really on.
void Retune(std::vector<u8>& frame, u8 channel)
{
    for (size_t i = 36; i + 2 <= frame.size() && i + 2 + frame[i + 1] <= frame.size(); i += 2 + frame[i + 1])
        if (frame[i] == 3 && frame[i + 1] == 1) frame[i + 2] = channel;
}

// Whether two beacons say the same: the sequence number and the timestamp are the adapter's own.
bool SameBeacon(const std::vector<u8>& a, const u8* b, size_t length)
{
    return a.size() == length && length >= 36 && !std::memcmp(a.data(), b, 22) && !std::memcmp(a.data() + 32, b + 32, length - 32);
}

// What the ACK shell beacons while the game is not hosting: another BSSID and no Nintendo element, nothing a DS can take for the
// room or join.
std::vector<u8> IdleBeacon(const std::vector<u8>& room)
{
    std::vector<u8> idle(room.begin(), room.begin() + 36);
    idle[10] = idle[16] = room[10] ^ 0x02; // locally administered
    for (size_t i = 36; i + 2 <= room.size() && i + 2 + room[i + 1] <= room.size(); i += 2 + room[i + 1])
        if (room[i] != 0xDD) idle.insert(idle.end(), room.begin() + i, room.begin() + i + 2 + room[i + 1]);
    return idle;
}

}

LdndMP::LdndMP() noexcept
{
    const char* env = std::getenv("MELONDS_NIFI_LDND");
    if (env && env[0] == '\\') PipePath = env;
    const char* ack = std::getenv("MELONDS_NIFI_LDND_ACK");
    if (ack && std::strcmp(ack, "melonds") == 0) Ack = AckMode::MelonDS;
    else if (ack && std::strcmp(ack, "none") == 0) Ack = AckMode::None;
    const char* beacon = std::getenv("MELONDS_NIFI_LDND_BEACON");
    UseAp = !(beacon && std::strcmp(beacon, "inject") == 0);
    InjectBeacons = !UseAp;
    const char* count = std::getenv("MELONDS_NIFI_ACK_COUNT");
    if (count && std::strcmp(count, "melonds") == 0) AckCountFromMelonDS = true;
    else if (count && *count) AckCount = (u16)std::strtoul(count, nullptr, 0);
    ReplyTimeoutMs = std::max(1, EnvInt("MELONDS_NIFI_REPLY_TIMEOUT", 15));
    QuickAuth = EnvInt("MELONDS_NIFI_QUICK_AUTH", 1) != 0;
    QuickAssoc = EnvInt("MELONDS_NIFI_QUICK_ASSOC", -1);
    const int channel = EnvInt("MELONDS_NIFI_CHANNEL", 0);
    if (channel >= 1 && channel <= 13) AirChannel = (u8)channel;
}

LdndMP::~LdndMP() noexcept
{
    Stop();
}

void LdndMP::OpenLogs()
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (LogFile) return;
    const char* dirEnv = std::getenv("MELONDS_NIFI_LOG_DIR");
    std::filesystem::path dir = (dirEnv && *dirEnv) ? dirEnv : "nifi-logs";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    char stamp[40];
    const std::time_t now = std::time(nullptr);
    std::strftime(stamp, sizeof(stamp), "nifi-usb-%Y%m%d-%H%M%S", std::localtime(&now));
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
    Log(LogLevel::Info, "USB Wi-Fi NiFi: logging to %s and .pcap\n", log.string().c_str());
}

void LdndMP::CloseLogs()
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (LogFile) std::fclose(LogFile);
    if (PcapFile) std::fclose(PcapFile);
    LogFile = nullptr;
    PcapFile = nullptr;
}

void LdndMP::LogLine(const char* fmt, ...)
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

void LdndMP::PcapFrame(const u8* mpdu, size_t length)
{
    std::lock_guard<std::mutex> lock(FileLock);
    if (!PcapFile || !length) return;
    const auto us = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count();
    const u32 record[4] = {(u32)(us / 1000000), (u32)(us % 1000000), (u32)length, (u32)length};
    std::fwrite(record, sizeof(record), 1, PcapFile);
    std::fwrite(mpdu, length, 1, PcapFile);
    std::fflush(PcapFile);
}

void LdndMP::Begin(int inst)
{
    (void)inst;
    if (Users++ == 0) Start();
}

void LdndMP::End(int inst)
{
    (void)inst;
    if (Users > 0 && --Users == 0) Stop();
}

void LdndMP::Start()
{
    if (Running) return;
    OpenLogs();
    LogLine("USB Wi-Fi adapter through ldnd.exe (%s); beacons %s; MP ACK %s, count %s%04X; replies waited for %d ms; quick "
            "authentication %s; quick association %s",
            PipePath.empty() ? "\\\\.\\pipe\\ldnd" : PipePath.c_str(),
            UseAp ? "from the ACK shell (the adapter's AP interface)" : "injected as melonDS sends them, no ACK shell",
            Ack == AckMode::WithCmd ? "right behind each CMD, every client heard" : Ack == AckMode::MelonDS ? "melonDS's own" : "none",
            AckCountFromMelonDS ? "melonDS's, first " : "", AckCount, ReplyTimeoutMs, QuickAuth ? "on" : "off",
            QuickAssoc == 0 ? "off" : QuickAssoc > 0 ? "every host" : "Download Play hosts");
    LogLine("the adapter stays on channel %u (MELONDS_NIFI_CHANNEL changes it)", AirChannel.load());
    LastReport = std::chrono::steady_clock::now();
    Running = true;
    Control = std::thread([this] { ControlLoop(); });
}

void LdndMP::Stop()
{
    if (!Running && !Control.joinable()) return;
    Running = false;
    CtlCv.notify_all();
    if (Control.joinable()) Control.join();
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        Hosting = false;
        AwaitingReplies = false;
        Packets.clear();
        ClientAid.clear();
        QuickAuthAt.clear();
        QuickAssocAt.clear();
        HeldAssoc.clear();
    }
    {
        std::lock_guard<std::mutex> lock(CtlLock);
        LatestBeacon.clear();
        BeaconDirty = false;
    }
    ReplyCv.notify_all();
    LogLine("closed");
    CloseLogs();
}

bool LdndMP::OpenRadio()
{
    const u8 channel = AirChannel;
    if (!Rf.Open(PipePath, channel, [this](const u8* mpdu, size_t length, u8 rate, bool bad) { OnFrame(mpdu, length, rate, bad); }))
        return false;
    InjectBeacons = !UseAp;
    RoomOnAir = false;
    NextApTry = {};
    Log(LogLevel::Info, "USB Wi-Fi NiFi: ldnd ready, adapter %s, channel %u\n", Rf.Describe().c_str(), channel);
    LogLine("ldnd ready: adapter %s, monitor on channel %u", Rf.Describe().c_str(), channel);
    return true;
}

bool LdndMP::StartShell(const std::vector<u8>& beacon, u16 tu)
{
    // The channel asked for, then the ones no adapter refuses.
    const u8 wanted = AirChannel;
    std::vector<u8> channels = {wanted};
    for (u8 c : kFallbackChannels)
        if (c != wanted) channels.push_back(c);
    const u8* mac = beacon.data() + 10;
    for (u8 channel : channels)
    {
        std::vector<u8> tuned = beacon;
        Retune(tuned, channel);
        const auto t0 = std::chrono::steady_clock::now();
        if (!Rf.StartAp(mac, channel, tuned.data(), tuned.size()))
        {
            Log(LogLevel::Warn, "USB Wi-Fi NiFi: cannot host on channel %u: %s\n", channel, Rf.Error().c_str());
            LogLine("ACK shell refused on channel %u: %s", channel, Rf.Error().c_str());
            continue;
        }
        AirChannel = channel;
        std::memcpy(ApMac, mac, 6);
        const double up = MsSince(t0);
        if (!Rf.SetDsBasicRates()) LogLine("ACKs at the adapter's default rates: %s", Rf.Error().c_str());
        Log(LogLevel::Info, "USB Wi-Fi NiFi: hosting as %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU\n", mac[0], mac[1],
            mac[2], mac[3], mac[4], mac[5], channel, tu);
        LogLine("ACK shell up in %.1f ms, and stays up: %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU (the "
                "adapter's)",
                up, mac[0], mac[1], mac[2], mac[3], mac[4], mac[5], channel, tu);
        return true;
    }
    return false;
}

void LdndMP::ControlLoop()
{
    // The radio's slow side (netlink round trips through ldnd): opening, the channel, the ACK shell and its beacon. Frames to send
    // never wait on it.
    auto nextOpen = std::chrono::steady_clock::now();
    std::string lastOpenError;
    while (Running)
    {
        const auto now = std::chrono::steady_clock::now();
        if (!Ready && now >= nextOpen)
        {
            if (OpenRadio())
            {
                Ready = true;
                lastOpenError.clear();
            }
            else
            {
                if (Rf.Error() != lastOpenError)
                {
                    lastOpenError = Rf.Error();
                    Log(LogLevel::Error, "USB Wi-Fi NiFi: %s (trying again every %d s)\n", lastOpenError.c_str(), kOpenRetryMs / 1000);
                    LogLine("ldnd: %s", lastOpenError.c_str());
                }
                Rf.Close();
                nextOpen = now + std::chrono::milliseconds(kOpenRetryMs);
            }
        }
        if (Ready && !Rf.IsOpen())
        {
            Log(LogLevel::Error, "USB Wi-Fi NiFi: lost ldnd: %s\n", Rf.Error().c_str());
            LogLine("lost ldnd: %s", Rf.Error().c_str());
            Ready = false;
            Rf.Close();
            nextOpen = now + std::chrono::milliseconds(kOpenRetryMs);
            continue;
        }

        std::vector<u8> beacon;
        bool dirty;
        std::chrono::steady_clock::time_point lastAt;
        u16 tu;
        {
            std::unique_lock<std::mutex> lock(CtlLock);
            CtlCv.wait_for(lock, std::chrono::milliseconds(20), [this] { return BeaconArrived || !Running; });
            if (!Running) break;
            dirty = BeaconDirty;
            BeaconDirty = false;
            BeaconArrived = false;
            beacon = LatestBeacon;
            lastAt = LastBeaconAt;
            tu = BeaconTu;
        }
        if (!Ready || beacon.size() < 36) continue;

        if (!UseAp) continue; // injected by SendPacket

        // melonDS's host stopped beaconing (scanning between Union Room bursts, or closed): the room is off the air with it, but
        // the ACK shell stays. Starting it takes longer than a whole burst.
        const bool live = std::chrono::steady_clock::now() - lastAt <= std::chrono::microseconds((u64)tu * 1024 * 3 / 2) ||
                          NowMs() - LastClientMs <= kClientHoldMs;

        if (Rf.ApUp() && !MacEqual(beacon.data() + 10, ApMac))
        {
            LogLine("another host MAC: ACK shell restarted");
            Rf.StopAp();
        }
        if (!Rf.ApUp())
        {
            if (!live || std::chrono::steady_clock::now() < NextApTry) continue;
            if (StartShell(beacon, tu))
            {
                InjectBeacons = false;
                RoomOnAir = true;
                RoomBursts++;
                BeaconUpdateFailures = 0;
                continue;
            }
            NextApTry = std::chrono::steady_clock::now() + std::chrono::milliseconds(kApRetryMs);
            if (!InjectBeacons)
                LogLine("no ACK shell: melonDS's beacons injected instead, no 802.11 ACKs (trying again every %d s)", kApRetryMs / 1000);
            InjectBeacons = true;
            Rf.SetChannel(AirChannel);
            continue;
        }

        if (live ? (!dirty && RoomOnAir) : !RoomOnAir) continue;
        if (live) Retune(beacon, AirChannel);
        else beacon = IdleBeacon(beacon);
        const auto t0 = std::chrono::steady_clock::now();
        if (Rf.UpdateBeacon(beacon.data(), beacon.size()))
        {
            BeaconUpdates++;
            BeaconUpdateFailures = 0;
            BeaconUpdateMsMax = std::max(BeaconUpdateMsMax, MsSince(t0));
            if (live && !RoomOnAir) RoomBursts++;
            RoomOnAir = live;
        }
        else
        {
            LogLine("beacon update: %s", Rf.Error().c_str());
            {
                std::lock_guard<std::mutex> lock(CtlLock);
                BeaconDirty = true; // again
            }
            if (++BeaconUpdateFailures >= 3)
            {
                LogLine("ACK shell restarted");
                Rf.StopAp();
            }
        }
    }
    Ready = false;
    Rf.Close();
}

void LdndMP::Process()
{
    const auto now = std::chrono::steady_clock::now();
    if (now - LastReport < std::chrono::seconds(5)) return;
    LastReport = now;
    if (!CmdsSent && !FramesOut) return;
    const double avg = ReplyTimings ? ReplyMsTotal / ReplyTimings : 0.0;
    Log(LogLevel::Info,
        "USB Wi-Fi NiFi: %u CMDs, %u answered, %u not; first reply %.1f ms after the CMD on average, %.1f at most; %u late replies "
        "dropped; %u frames in, %u out; %u beacon updates\n",
        CmdsSent, RepliesHeard, RepliesMissed, avg, ReplyMsMax, LateReplies, FramesIn, FramesOut, BeaconUpdates);
    LogLine("status: %u CMDs, %u answered, %u not; first reply avg %.2f max %.2f ms; %u late; %u frames in, %u out; %u beacon "
            "updates, %.1f ms at most; the room on air %u times; %u sends failed",
            CmdsSent, RepliesHeard, RepliesMissed, avg, ReplyMsMax, LateReplies, FramesIn, FramesOut, BeaconUpdates,
            BeaconUpdateMsMax, RoomBursts, InjectFailures);
    ReplyMsTotal = 0;
    ReplyMsMax = 0;
    ReplyTimings = 0;
}

int LdndMP::SendPacket(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!Ready || !ParseFrame(data, len, f)) return 0;
    const u16 fc = f.mpdu[0] | (f.mpdu[1] << 8);
    std::vector<u8> retuned;
    if (((fc & 0x00FC) == 0x0080 || (fc & 0x00FC) == 0x0050) && f.length >= 36)
    {
        retuned.assign(f.mpdu, f.mpdu + f.length);
        Retune(retuned, AirChannel);
        f.mpdu = retuned.data();
    }

    if ((fc & 0x00FC) == 0x0080 && f.length >= 36)
    {
        // A beacon: the ACK shell's from now on (the control thread hands it over), or out as it comes without one.
        const u16 tu = f.mpdu[32] | (f.mpdu[33] << 8);
        bool newHost;
        {
            std::lock_guard<std::mutex> lock(QueueLock);
            newHost = !Hosting || !MacEqual(f.mpdu + 10, HostMac);
            Hosting = true;
            std::memcpy(HostMac, f.mpdu + 10, 6);
            if (f.channel != Channel && !newHost) LogLine("melonDS's channel %u -> %u", Channel, f.channel);
            Channel = f.channel;
        }
        if (newHost)
            LogLine("melonDS hosts as %02X:%02X:%02X:%02X:%02X:%02X on channel %u, beacon every %u TU", f.mpdu[10], f.mpdu[11],
                    f.mpdu[12], f.mpdu[13], f.mpdu[14], f.mpdu[15], f.channel, tu);
        DownloadPlayHost = IsDownloadPlayBeacon(f.mpdu, f.length);
        {
            std::lock_guard<std::mutex> lock(CtlLock);
            // Only news is worth an update: each one costs the adapter up to 16 ms of USB traffic. The control thread puts the room
            // on air by itself when it was off (RoomOnAir).
            if (!SameBeacon(LatestBeacon, f.mpdu, f.length)) BeaconDirty = true;
            LatestBeacon.assign(f.mpdu, f.mpdu + f.length);
            LastBeaconAt = std::chrono::steady_clock::now();
            BeaconTu = tu;
            BeaconArrived = true;
        }
        CtlCv.notify_one();
        if (InjectBeacons)
        {
            if (!Rf.Inject(f.mpdu, f.length, AirRate(f.rate), true)) InjectFailures++;
            PcapFrame(f.mpdu, f.length);
        }
        return len;
    }

    if ((fc & 0x00FC) == 0x00B0 && f.length >= 30 && (f.mpdu[26] | (f.mpdu[27] << 8)) == 1)
    {
        Log(LogLevel::Warn, "USB Wi-Fi NiFi: the game is joining the DS, which cannot work: the DS has to join the game\n");
        LogLine("melonDS is joining %02X:%02X:%02X:%02X:%02X:%02X: not possible (its replies would come too late). The other side has to "
                "start: in a Gen 4 Union Room, the retail DS talks to melonDS",
                f.mpdu[4], f.mpdu[5], f.mpdu[6], f.mpdu[7], f.mpdu[8], f.mpdu[9]);
    }

    {
        std::lock_guard<std::mutex> lock(QueueLock);
        if (!Hosting) return 0; // a host beacons before anything else
        if ((fc & 0x00FC) == 0x00B0 && f.length >= 30 && (f.mpdu[26] | (f.mpdu[27] << 8)) == 2)
        {
            // melonDS's own answer to an authentication answered here already (QuickAuth): not sent again.
            auto it = QuickAuthAt.find(MacKey(f.mpdu + 4));
            if (it != QuickAuthAt.end() && std::chrono::steady_clock::now() - it->second < std::chrono::seconds(2))
            {
                const double ms = MsSince(it->second);
                const u64 client = it->first;
                QuickAuthAt.erase(it);
                LogLine("melonDS's authentication response (status %u) dropped: answered %.1f ms earlier", f.mpdu[28] | (f.mpdu[29] << 8),
                        ms);
                auto held = HeldAssoc.find(client);
                if (held != HeldAssoc.end()) held->second.releaseAt = std::chrono::steady_clock::now() + std::chrono::milliseconds(5);
                return len;
            }
        }
        if ((fc & 0x00FC) == 0x0010 && f.length >= 30)
        {
            // An association response: the client's AID, for its replies.
            const u16 aid = (f.mpdu[28] | (f.mpdu[29] << 8)) & 0x3FFF;
            auto quick = QuickAssocAt.find(MacKey(f.mpdu + 4));
            if (quick != QuickAssocAt.end() && std::chrono::steady_clock::now() - quick->second.first < std::chrono::seconds(2))
            {
                // melonDS's own answer to an association answered here already (QuickAssoc): not sent again.
                const double ms = MsSince(quick->second.first);
                const u16 given = quick->second.second;
                const u16 status = f.mpdu[26] | (f.mpdu[27] << 8);
                QuickAssocAt.erase(quick);
                LogLine("melonDS's association response (status %u, AID %u) dropped: answered %.1f ms earlier with AID %u%s", status, aid,
                        ms, given, (status != 0 || aid != given) ? " -- MISMATCH: the DS and melonDS disagree" : "");
                if (aid >= 1 && aid <= 15) ClientAid[MacKey(f.mpdu + 4)] = aid;
                return len;
            }
            if (aid >= 1 && aid <= 15) ClientAid[MacKey(f.mpdu + 4)] = aid;
            MissedInRow = 0; // a new join: the whole timeout again
        }
    }
    const bool group = f.mpdu[4] & 1;
    if (!Rf.Inject(f.mpdu, f.length, AirRate(f.rate), group)) InjectFailures++;
    FramesOut++;
    PcapFrame(f.mpdu, f.length);
    LogLine("out: fc %04X to %02X:%02X:%02X:%02X:%02X:%02X, %d B at %s", fc, f.mpdu[4], f.mpdu[5], f.mpdu[6], f.mpdu[7], f.mpdu[8],
            f.mpdu[9], f.length, f.rate == 0x14 ? "2M" : "1M");
    return len;
}

int LdndMP::RecvPacket(int inst, u8* data, u64* timestamp)
{
    (void)inst;
    std::lock_guard<std::mutex> lock(QueueLock);
    const auto now = std::chrono::steady_clock::now();
    for (auto it = HeldAssoc.begin(); it != HeldAssoc.end();)
    {
        if (now >= it->second.releaseAt || now - it->second.heldAt > std::chrono::seconds(1))
        {
            LogLine("association request released to melonDS after %.1f ms", MsSince(it->second.heldAt));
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

int LdndMP::SendCmd(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!Ready || !ParseFrame(data, len, f) || f.length < 28) return 0;
    u8 host[6];
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        if (!Hosting) return 0;
        std::memcpy(host, HostMac, 6);
        for (auto& r : Replies) r.clear();
        ReplyMask = 0;
        AwaitingReplies = true;
        CmdSeq = (u16)((f.mpdu[22] | (f.mpdu[23] << 8)) >> 4);
        CmdSentAt = std::chrono::steady_clock::now();
        FirstReplyAt = {};
        if (!ClientAid.empty()) LastClientMs = NowMs();
    }
    const u8 rate = AirRate(f.rate);
    bool ok = Rf.Inject(f.mpdu, f.length, rate, true);
    if (Ack == AckMode::WithCmd)
    {
        // The MP ACK, queued right behind the CMD: the adapter sends it as soon as the medium is free, which is after the DS's
        // reply (its SIFS is shorter than the adapter's DIFS). As melonDS builds it (Wifi::SendMPAck), every client heard.
        u8 ack[28] = {};
        ack[0] = 0x18; // data + CF-Ack, from the DS
        ack[1] = 0x02;
        std::memcpy(ack + 4, kMpAck, 6);
        std::memcpy(ack + 10, host, 6);
        std::memcpy(ack + 16, host, 6);
        const u16 sc = (u16)(((CmdSeq + 1) & 0x0FFF) << 4);
        ack[22] = (u8)sc;
        ack[23] = (u8)(sc >> 8);
        ack[24] = (u8)AckCount;
        ack[25] = (u8)(AckCount >> 8);
        ok = Rf.Inject(ack, sizeof(ack), rate, true) && ok;
        PcapFrame(f.mpdu, f.length);
        PcapFrame(ack, sizeof(ack));
    }
    else
        PcapFrame(f.mpdu, f.length);
    if (!ok) InjectFailures++;
    CmdsSent++;
    return len;
}

int LdndMP::SendReply(int inst, u8* data, int len, u64 timestamp, u16 aid)
{
    // melonDS as the client of a retail host: not possible from here (the reply is due a SIFS after the CMD).
    (void)inst;
    (void)data;
    (void)len;
    (void)timestamp;
    (void)aid;
    return 0;
}

int LdndMP::SendAck(int inst, u8* data, int len, u64 timestamp)
{
    (void)inst;
    (void)timestamp;
    Frame f;
    if (!ParseFrame(data, len, f) || f.length < 28) return len;
    if (AckCountFromMelonDS) AckCount = f.mpdu[24] | (f.mpdu[25] << 8);
    if (Ack == AckMode::MelonDS && Ready)
    {
        if (!Rf.Inject(f.mpdu, f.length, AirRate(f.rate), true)) InjectFailures++;
        PcapFrame(f.mpdu, f.length);
    }
    return len;
}

int LdndMP::RecvHostPacket(int inst, u8* data, u64* timestamp)
{
    (void)inst;
    (void)data;
    if (timestamp) *timestamp = 0;
    return 0;
}

u16 LdndMP::RecvReplies(int inst, u8* data, u64 timestamp, u16 aidmask)
{
    (void)inst;
    (void)timestamp;
    std::unique_lock<std::mutex> lock(QueueLock);
    if (!AwaitingReplies) return 0;
    // The replies come back through the adapter's USB and ldnd's pipe a few ms after the CMD: waited for until every client
    // melonDS asks for has answered, or the timeout.
    ReplyWanted = aidmask;
    const bool deaf = MissedInRow >= kDeafAfter && MissedInRow % 8 != 0;
    ReplyCv.wait_for(lock, std::chrono::milliseconds(deaf ? std::min(kDeafWaitMs, ReplyTimeoutMs) : ReplyTimeoutMs),
                     [&] { return (ReplyMask & aidmask) == aidmask || !AwaitingReplies; });
    const u16 got = ReplyMask & aidmask;
    const double waited = MsSince(CmdSentAt);
    const double first = FirstReplyAt == std::chrono::steady_clock::time_point{}
                             ? -1.0
                             : std::chrono::duration<double, std::milli>(FirstReplyAt - CmdSentAt).count();
    LogLine("CMD %4u wants %04X: got %04X, first reply %s%.2f ms after it, returned after %.2f ms", CmdSeq, aidmask, got,
            first < 0 ? "none " : "", first < 0 ? 0.0 : first, waited);
    if (first >= 0)
    {
        ReplyMsTotal += first;
        ReplyTimings++;
        if (first > ReplyMsMax) ReplyMsMax = first;
    }
    AwaitingReplies = false;
    ReplyWanted = 0;
    for (int aid = 1; aid < 16; aid++)
    {
        if (!(got & (1 << aid))) continue;
        const std::vector<u8>& r = Replies[aid];
        std::memcpy(&data[(aid - 1) * kReplySlot], r.data(), r.size());
    }
    if (got)
    {
        RepliesHeard++;
        MissedInRow = 0;
    }
    else
    {
        RepliesMissed++;
        if (++MissedInRow == kDeafAfter)
        {
            Log(LogLevel::Warn, "USB Wi-Fi NiFi: the DS joined but answers nothing. The adapter may be sending too fast for a DS\n");
            LogLine("no reply to %u CMDs in a row: the DS does not hear them (an adapter whose driver ignores the rate asked for, such as "
                    "rtl8xxxu, sends them too fast for a DS). Waiting %d ms from now on, the whole timeout every eighth time",
                    kDeafAfter, std::min(kDeafWaitMs, ReplyTimeoutMs));
        }
    }
    return got;
}

void LdndMP::OnFrame(const u8* m, size_t length, u8 rate, bool badFcs)
{
    // On ldnd's reader thread.
    if (badFcs || length < 24 || length > 0x948 - 16) return;
    const u8 type = (m[0] >> 2) & 3;
    if (type == 1) return; // control frames: the adapter's business
    u8 host[6];
    bool hosting;
    u8 channel;
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        hosting = Hosting;
        std::memcpy(host, HostMac, 6);
        channel = Channel;
    }
    if (hosting && MacEqual(m + 10, host)) return; // ours, heard back
    PcapFrame(m, length);
    if (hosting && !(m[4] & 1) && !MacEqual(m + 4, host)) return; // the neighbours' traffic: melonDS has no use for it

    // As melonDS takes it: 12-byte header (rate, channel, frame length with the FCS), then the frame and a blank FCS.
    std::vector<u8> packet(12 + length + 4, 0);
    packet[8] = rate == 4 ? 0x14 : 0x0A;
    packet[9] = channel; // with the override too, as if on melonDS's own channel
    const u16 framelen = (u16)(length + 4);
    packet[10] = (u8)framelen;
    packet[11] = (u8)(framelen >> 8);
    std::memcpy(packet.data() + 12, m, length);

    if (hosting)
    {
        // An open-system authentication request to the emulated host: answered from here at once (QuickAuth); melonDS's own
        // answer comes ~40 ms later, at the edge of what a retail DS waits for.
        if (QuickAuth && length >= 30 && (m[0] & 0xFC) == 0xB0 && MacEqual(m + 4, host) && (m[24] | (m[25] << 8)) == 0 &&
            (m[26] | (m[27] << 8)) == 1)
            QuickAuthenticate(m);
        // An association request: answered at once too (QuickAssoc), by default for Download Play hosts.
        if ((QuickAssoc > 0 || (QuickAssoc < 0 && DownloadPlayHost)) && (m[0] & 0xFC) == 0x00 && MacEqual(m + 4, host))
            QuickAssociate(m);
    }

    std::lock_guard<std::mutex> lock(QueueLock);
    if (type == 2 && MacEqual(m + 16, kMpReply))
    {
        // A client's reply to the CMD just sent: only while RecvReplies waits for it (a later one came too late for its ACK).
        if (!Hosting || !MacEqual(m + 4, HostMac)) return;
        if (!AwaitingReplies)
        {
            LateReplies++;
            LogLine("late reply from %02X:%02X:%02X:%02X:%02X:%02X (%zu B) after CMD %u: dropped", m[10], m[11], m[12], m[13], m[14],
                    m[15], length, CmdSeq);
            return;
        }
        auto it = ClientAid.find(MacKey(m + 10));
        const u16 aid = it != ClientAid.end() ? it->second : 1;
        if (packet.size() > kReplySlot) return;
        if (FirstReplyAt == std::chrono::steady_clock::time_point{}) FirstReplyAt = std::chrono::steady_clock::now();
        Replies[aid] = std::move(packet);
        ReplyMask |= (u16)(1 << aid);
        if ((ReplyMask & ReplyWanted) == ReplyWanted && ReplyWanted) ReplyCv.notify_all();
        return;
    }
    if (MacEqual(m + 4, kMpCmd) || MacEqual(m + 4, kMpAck)) return; // another host's
    FramesIn++;
    const u16 fc = m[0] | (m[1] << 8);
    if ((fc & 0x00FC) != 0x0080) // other rooms' beacons: in the pcap only
        LogLine("in: fc %04X from %02X:%02X:%02X:%02X:%02X:%02X to %02X:%02X:%02X:%02X:%02X:%02X, %zu B", fc, m[10], m[11], m[12],
                m[13], m[14], m[15], m[4], m[5], m[6], m[7], m[8], m[9], length);
    const auto authed = QuickAuthAt.find(MacKey(m + 10));
    if ((fc & 0x00FC) == 0x0000 && Hosting && MacEqual(m + 4, HostMac) && authed != QuickAuthAt.end() &&
        std::chrono::steady_clock::now() - authed->second < std::chrono::seconds(2))
    {
        // An association request before melonDS has answered this client's authentication: held, as melonDS would otherwise take
        // it for a class 2 frame from a client it has not authenticated and deauthenticate the DS.
        HeldFrame& held = HeldAssoc[MacKey(m + 10)];
        held.heldAt = std::chrono::steady_clock::now();
        held.releaseAt = std::chrono::steady_clock::time_point::max();
        held.packet = std::move(packet);
        LogLine("association request held until melonDS has answered the authentication");
        return;
    }
    if (Packets.size() < 256) Packets.push_back(std::move(packet));
}

void LdndMP::QuickAuthenticate(const u8* request)
{
    // The answer an open-system host always gives: transaction 2, status 0. From the host's address, at 2 Mbps.
    LastClientMs = NowMs();
    double sinceBeacon;
    {
        std::lock_guard<std::mutex> lock(CtlLock);
        sinceBeacon = MsSince(LastBeaconAt);
    }
    u8 frame[30] = {};
    {
        std::lock_guard<std::mutex> lock(QueueLock);
        frame[0] = 0xB0; // authentication
        std::memcpy(frame + 4, request + 10, 6);
        std::memcpy(frame + 10, HostMac, 6);
        std::memcpy(frame + 16, HostMac, 6);
        const u16 sc = (u16)((MgmtSeq++ & 0x0FFF) << 4);
        frame[22] = (u8)sc;
        frame[23] = (u8)(sc >> 8);
        frame[26] = 2; // transaction 2; algorithm 0 and status 0 are the zeros around it
        QuickAuthAt[MacKey(request + 10)] = std::chrono::steady_clock::now();
    }
    if (!Rf.Inject(frame, sizeof(frame), 4, false)) InjectFailures++;
    PcapFrame(frame, sizeof(frame));
    LogLine("quick authentication: answered %02X:%02X:%02X:%02X:%02X:%02X, %.0f ms after melonDS's last beacon%s", request[10],
            request[11], request[12], request[13], request[14], request[15], sinceBeacon,
            (request[1] & 0x08) ? " (a retry: the DS heard no ACK)" : "");
}

void LdndMP::QuickAssociate(const u8* request)
{
    // What a DS host answers: capability 0x0021, status 0, the client's AID with the top two bits set, and the 1 and 2 Mbps
    // rates. The AID: the one this client has already, else the lowest free one.
    LastClientMs = NowMs();
    u8 frame[34] = {};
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
        if (!aid) return; // full: melonDS answers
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
        QuickAssocAt[MacKey(request + 10)] = {std::chrono::steady_clock::now(), aid};
        ClientAid[MacKey(request + 10)] = aid;
        MissedInRow = 0;
    }
    if (!Rf.Inject(frame, sizeof(frame), 4, false)) InjectFailures++;
    PcapFrame(frame, sizeof(frame));
    LogLine("quick association: answered %02X:%02X:%02X:%02X:%02X:%02X with AID %u", request[10], request[11], request[12], request[13],
            request[14], request[15], aid);
}

}
