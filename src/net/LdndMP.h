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

#ifndef LDNDMP_H
#define LDNDMP_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"
#include "MPInterface.h"
#include "ldnd/nl80211-radio.h"

namespace melonDS
{

// Local multiplayer with a real Nintendo DS through a USB Wi-Fi adapter run by the legacy ldnd.exe (0.0.5), as Azahar-UDS's
// 3DS local wireless and mGBA-LDN's Switch link do it (Windows only). melonDS is the host and the retail DS the client, as with
// the ESP32 board (ESP32MP.h); the adapter is reached as net/ldnd/nl80211-radio.h describes:
// - melonDS's beacons become the beacon of an AP interface with the emulated host's MAC (the ACK shell): the adapter sends them
//   on its own clock and acknowledges the DS's authentication and association requests in hardware. melonDS's latest beacon
//   replaces the last (SET_BEACON); the AP stops when melonDS stops beaconing (a Union Room host's scans between bursts).
//   MELONDS_NIFI_LDND_BEACON=inject sends melonDS's beacons as they come instead, with no ACK shell (nor 802.11 ACKs).
// - Every other frame melonDS sends goes out through the monitor interface as it is.
// - A CMD goes out with the MP ACK right behind it (the adapter sends it once the medium is free, i.e. after the DS's reply):
//   melonDS's own ACK comes milliseconds later, too late. That ACK says every client was heard, as the ESP32's optimistic mode.
//   MELONDS_NIFI_LDND_ACK=melonds sends melonDS's own instead, =none no ACK at all.
// - The DS's replies come back for RecvReplies, which waits for them up to MELONDS_NIFI_REPLY_TIMEOUT ms (15); everything else
//   it sends for RecvPacket.
// Shared with ESP32MP: MELONDS_NIFI_ACK_COUNT, MELONDS_NIFI_QUICK_AUTH, MELONDS_NIFI_QUICK_ASSOC, MELONDS_NIFI_CHANNEL and the
// session logs (MELONDS_NIFI_LOG_DIR: nifi-usb-<time>.log and .pcap).
//
// On with Config > Wifi settings' "USB Wi-Fi adapter (ldnd.exe)" (Ldnd.Enabled), or MELONDS_NIFI_LDND (1, or ldnd's pipe path).
class LdndMP : public MPInterface
{
public:
    LdndMP() noexcept;
    LdndMP(const LdndMP&) = delete;
    LdndMP& operator=(const LdndMP&) = delete;
    ~LdndMP() noexcept override;

    void Process() override;

    void Begin(int inst) override;
    void End(int inst) override;

    int SendPacket(int inst, u8* data, int len, u64 timestamp) override;
    int RecvPacket(int inst, u8* data, u64* timestamp) override;
    int SendCmd(int inst, u8* data, int len, u64 timestamp) override;
    int SendReply(int inst, u8* data, int len, u64 timestamp, u16 aid) override;
    int SendAck(int inst, u8* data, int len, u64 timestamp) override;
    int RecvHostPacket(int inst, u8* data, u64* timestamp) override;
    u16 RecvReplies(int inst, u8* data, u64 timestamp, u16 aidmask) override;

private:
    enum class AckMode
    {
        WithCmd,
        MelonDS,
        None,
    };

    void Start();
    void Stop();
    void ControlLoop();
    bool OpenRadio();
    void OnFrame(const u8* mpdu, size_t length, u8 rate, bool badFcs);
    void QuickAuthenticate(const u8* request);
    void QuickAssociate(const u8* request);
    u8 AirChannel(u8 emulated) const { return ChannelOverride ? ChannelOverride : emulated; }

    void OpenLogs();
    void CloseLogs();
    void LogLine(const char* fmt, ...);
    void PcapFrame(const u8* mpdu, size_t length);
    std::mutex FileLock;
    FILE* LogFile = nullptr;
    FILE* PcapFile = nullptr;
    std::chrono::steady_clock::time_point LogStart;

    Ldnd::Radio Rf;
    std::string PipePath;
    int Users = 0;
    std::atomic<bool> Running{false};
    std::atomic<bool> Ready{false}; // the radio is open
    std::thread Control;

    // What the control thread makes of melonDS's beacons (under CtlLock).
    std::mutex CtlLock;
    std::condition_variable CtlCv;
    std::vector<u8> LatestBeacon; // the MPDU, channel override applied
    u8 LatestChannel = 0;
    bool BeaconDirty = false;
    std::chrono::steady_clock::time_point LastBeaconAt;
    u16 BeaconTu = 0;
    // The ACK shell as started (control thread only).
    u8 ApMac[6] = {};
    u8 ApChannel = 0;
    u16 ApTu = 0;
    bool ApFailed = false;      // START_AP refused for this host: its beacons are injected instead
    u8 MonitorChannel = 0;      // the monitor's channel while there is no AP
    u32 BeaconUpdates = 0, BeaconUpdateFailures = 0;
    // melonDS's beacons go out as they come (no ACK shell: MELONDS_NIFI_LDND_BEACON=inject, or START_AP refused for this host);
    // otherwise the adapter sends them.
    std::atomic<bool> InjectBeacons{false};
    bool UseAp = true;                 // MELONDS_NIFI_LDND_BEACON
    u8 ChannelOverride = 0;

    std::mutex QueueLock; // the host, the frames heard, the replies
    std::condition_variable ReplyCv;
    bool Hosting = false;
    u8 HostMac[6] = {};
    u8 Channel = 0; // melonDS's
    std::atomic<bool> DownloadPlayHost{false};
    std::deque<std::vector<u8>> Packets; // melonDS frames: 12-byte header, then the MPDU with its FCS
    std::vector<u8> Replies[16];
    u16 ReplyMask = 0;
    u16 ReplyWanted = 0;
    bool AwaitingReplies = false;
    u16 CmdSeq = 0;
    std::chrono::steady_clock::time_point CmdSentAt, FirstReplyAt;
    std::map<u64, u16> ClientAid;

    AckMode Ack = AckMode::WithCmd;
    u16 AckCount = 0x0054;
    bool AckCountFromMelonDS = false;
    int ReplyTimeoutMs = 15;
    bool QuickAuth = true;
    int QuickAssoc = -1;
    u16 MgmtSeq = 0;
    std::map<u64, std::chrono::steady_clock::time_point> QuickAuthAt;
    std::map<u64, std::pair<std::chrono::steady_clock::time_point, u16>> QuickAssocAt;
    struct HeldFrame
    {
        std::chrono::steady_clock::time_point heldAt, releaseAt;
        std::vector<u8> packet;
    };
    std::map<u64, HeldFrame> HeldAssoc;

    // Counters for the status line.
    unsigned CmdsSent = 0, RepliesHeard = 0, RepliesMissed = 0, LateReplies = 0, FramesIn = 0, FramesOut = 0, InjectFailures = 0;
    double ReplyMsTotal = 0, ReplyMsMax = 0;
    unsigned ReplyTimings = 0;
    std::chrono::steady_clock::time_point LastReport;
};

}

#endif // LDNDMP_H
