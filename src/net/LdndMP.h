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
// - The adapter stays on one channel, 7 or MELONDS_NIFI_CHANNEL's, whatever melonDS's is (its beacons say the adapter's): moving
//   takes an adapter 300-500 ms, longer than the 270 ms a Union Room host is up for, and a DS looks for rooms on 1, 7 and 13.
//   An adapter with no country set refuses to host on 13.
// - An AP interface with the emulated host's MAC (the ACK shell) is up from melonDS's first beacon to the end: the adapter
//   acknowledges the DS's authentication and association requests in hardware. While melonDS hosts, its latest beacon is the
//   AP's (SET_BEACON), sent by the adapter on its own clock; between a Union Room host's bursts, the AP sends an idle one that
//   is no DS's (IdleBeacon), so that a DS only finds the room while the game is there to answer.
//   MELONDS_NIFI_LDND_BEACON=inject sends melonDS's beacons as they come instead, with no ACK shell (nor 802.11 ACKs). Not on
//   Realtek adapters: Linux gives them injected beacons for the AP's beacon slot, which is off without one, and rtl8xxxu hears
//   nothing without one either.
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
    bool StartShell(const std::vector<u8>& beacon, u16 tu);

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
    std::vector<u8> LatestBeacon; // the MPDU
    bool BeaconDirty = false; // LatestBeacon says something else than the last one handed to the adapter
    bool BeaconArrived = false;
    std::chrono::steady_clock::time_point LastBeaconAt;
    u16 BeaconTu = 0;
    // The ACK shell as started (control thread only).
    u8 ApMac[6] = {};
    bool RoomOnAir = false; // the AP's beacon is melonDS's, not the idle one
    std::chrono::steady_clock::time_point NextApTry;
    u32 BeaconUpdates = 0, BeaconUpdateFailures = 0, RoomBursts = 0;
    double BeaconUpdateMsMax = 0;
    // melonDS's beacons go out as they come (no ACK shell: MELONDS_NIFI_LDND_BEACON=inject, or START_AP refused); otherwise the
    // adapter sends them.
    std::atomic<bool> InjectBeacons{false};
    bool UseAp = true; // MELONDS_NIFI_LDND_BEACON
    std::atomic<u8> AirChannel{7};
    // When a DS last was joining or in the room: its beacons then stay through a pause of melonDS's.
    std::atomic<s64> LastClientMs{-1000000};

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
    unsigned MissedInRow = 0; // CMDs without a reply since the last one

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
