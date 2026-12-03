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

#ifndef ESP32MP_H
#define ESP32MP_H

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "types.h"
#include "MPInterface.h"

struct UDSEsp32;
struct UDSEsp32NifiRx;
struct UDSEsp32NifiTx;
struct UDSEsp32NifiBeacon;

namespace melonDS
{

// Local multiplayer with a real Nintendo DS, through an ESP32 board running esp32-uds-bridge's NiFi host mode (its firmware's
// main/nifi_host.h). melonDS is the host and the retail DS the client: a client's reply has to start a SIFS after the host's CMD,
// which the DS's hardware does and nothing on the PC side could.
//
// What goes through the board:
// - melonDS's first beacon starts the board's host mode (with the emulated DS's MAC and channel); every beacon then goes out as
//   melonDS sends it, so the room is on the air only while the emulated DS hosts (a DS in the Union Room hosts in bursts between
//   scans), and a change of channel is a channel switch on the board.
// - Every other frame melonDS sends (authentication and association responses, data) goes out as it is.
// - A CMD goes out at once, and the board sends the MP ACK itself (melonDS's own would reach the air milliseconds too late): by
//   default as soon as it has heard the reply, with the true missed-clients bitmask, or after a fallback delay without one. That is
//   what pictochat-host's ESP32 modem does with real DSes (91-96% of polls answered). The other modes send it a set time after the
//   CMD, before the reply has been heard, so their bitmask is a guess: optimistic (every client heard) or pessimistic (none).
// - The DS's replies come back for RecvReplies; everything else it sends for RecvPacket.
//
// On with Config > Wifi settings' ESP32 checkbox (ESP32.Enabled, ESP32.Port: ConfigPort), or MELONDS_NIFI_ESP32. First-test
// settings, from the environment: MELONDS_NIFI_ESP32 (the board's port, or "auto"; overrides the Wifi settings), MELONDS_NIFI_ACK ("reply",
// "optimistic" or "pessimistic"), MELONDS_NIFI_ACK_DELAY (microseconds after the CMD's transmit-done: the fallback for "reply",
// 2000; the ACK's time for the others, 150) and MELONDS_NIFI_REPLY_TIMEOUT (the most milliseconds RecvReplies waits for the
// board's report on the CMD, 30).
class ESP32MP : public MPInterface
{
public:
    ESP32MP() noexcept;
    // The board's port when MELONDS_NIFI_ESP32 does not name one: the frontend's Wifi settings ("auto" or empty: found by its USB
    // ids). Read when an ESP32MP is made.
    static std::string ConfigPort;
    ESP32MP(const ESP32MP&) = delete;
    ESP32MP& operator=(const ESP32MP&) = delete;
    ~ESP32MP() noexcept override;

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

    // From the board (udsEsp32Poll, under PortLock).
    void OnRx(const UDSEsp32NifiRx* rx);
    void OnTx(const UDSEsp32NifiTx* tx);
    void OnStatus(u8 type, s32 result);
    void OnBoardLog(const char* text, size_t length); // the board's own log lines, into the nifi log
    void OnBeacon(const UDSEsp32NifiBeacon* beacon);  // a beacon the board sent in TSF mode
    // Whether the DS acknowledged a unicast management frame (an authentication or association response) the board sent.
    void OnTxDone(bool acked, const u8* frame, size_t copied);

private:
    bool Open();
    void Close();
    void ReaderLoop();
    void PollBoard();
    void StartHost(u8 channel, const u8* mac, u16 beaconTu, bool tsf = false);

    // Session logs, in MELONDS_NIFI_LOG_DIR (default nifi-logs, next to where melonDS was started): nifi-<time>.log (a line per
    // CMD, the frames other than CMDs and replies, refusals, late replies, the status lines) and nifi-<time>.pcap (802.11, every
    // frame melonDS sent through the board and every one the board heard; the board's own ACKs are not in it).
    void OpenLogs();
    void CloseLogs();
    void LogLine(const char* fmt, ...);
    void PcapFrame(const u8* mpdu, size_t length);
    std::mutex FileLock;
    FILE* LogFile = nullptr;
    FILE* PcapFile = nullptr;
    std::chrono::steady_clock::time_point LogStart;
    bool LastCmdBoardHeard = false; // the board heard a reply before its ACK (its report on the CMD)

    std::unique_ptr<UDSEsp32> Esp;
    bool Ready = false;
    int Users = 0;

    std::mutex PortLock; // the board: every udsEsp32 call
    std::thread Reader;
    std::atomic<bool> Running{false};

    std::mutex QueueLock; // what the board's callbacks hand over
    std::deque<std::vector<u8>> Packets; // melonDS frames: 12-byte header, then the MPDU with its FCS
    std::vector<u8> Replies[16];
    u16 ReplyMask = 0;
    bool AwaitingReplies = false;
    // The CMD RecvReplies waits on: its sequence number, and whether the board has reported it (NIFI_TX, sent once its ACK is
    // queued, after the replies it heard in time). Replies count only between the CMD and that report, so one that comes late
    // is never taken for the next CMD's.
    u16 CmdSeq = 0;
    bool CmdReported = false;
    std::chrono::steady_clock::time_point CmdSentAt;
    std::map<u64, u16> ClientAid;

    bool Hosting = false;
    u8 HostMac[6] = {};
    u8 Channel = 0;
    u16 BeaconTu = 0;
    std::vector<u8> LastBeacon;
    std::chrono::steady_clock::time_point LastBeaconAt; // for the log's beacon bursts
    // TSF mode (firmware with UDS_ESP32_FEATURE_NIFI_TSF): the board sends the beacons itself, just after its radio's own TSF
    // reaches each multiple of the beacon interval. The radio writes that TSF into every beacon whatever melonDS put there, and
    // a DS times its wake-ups from it, so beacons sent on melonDS's schedule came where the DS was not listening. melonDS's
    // beacons are the board's template, taken away when melonDS changes channel or stops beaconing (a board left beaconing on
    // its own advertised the room while melonDS was elsewhere). MELONDS_NIFI_TSF: -1 (the default) the Gen 5 games' hosts
    // (GGID 0x1380) only, 1 every host but Download Play's, 0 off. MELONDS_NIFI_TSF_CMD=1: each CMD also waits on the board
    // for its vblank (600 us past it). MELONDS_NIFI_TSF_COUNTER: which of the radio's counters. All under PortLock.
    int TsfSetting = -1;
    bool TsfCmd = false;
    u8 TsfCounter = 0;
    std::atomic<bool> TsfHost{false}; // this host's beacons are the board's
    std::vector<u8> TsfTemplate;      // what the board is sending; empty: nothing
    u32 TsfBeacons = 0;
    bool WantsTsf(const u8* mpdu, int length) const;
    void ClearTsfTemplate(const char* why);

    u8 AckMode;
    u16 AckDelayUs = 150;
    // A Download Play host's ACKs with MELONDS_NIFI_EARLY_ACK=1 (and MELONDS_NIFI_ACK unset): FIXED | OPTIMISTIC, sent the
    // CMD's reply time (its first u16, per client) + 20 us after the CMD's transmit-done (or MELONDS_NIFI_ACK_DELAY). The
    // REPLY mode waits until the board
    // has heard the reply, a few hundred us after it ends, and the downloaded HaxxStation client resent its "demomenu" request
    // in every reply for 45 s, never moving on, while a real station's client sent it once (2026-11-28): it took those ACKs
    // for missing. The cost: a reply the board missed is still reported heard to the DS (melonDS still learns the truth).
    bool AckModeFromEnv = false, AckDelayFromEnv = false, LoggedDownloadPlayAck = false;
    // This CMD's ACK is an early one: its report comes before the board has heard the reply, so RecvReplies waits up to
    // LateReplyGraceUs more for it, and OnRx takes it until RecvReplies returns (under QueueLock).
    bool EarlyAckThisCmd = false;
    bool EarlyAckOptIn = false, AssocQuietOptIn = false; // MELONDS_NIFI_EARLY_ACK / MELONDS_NIFI_ASSOC_QUIET, both off by default
    // The board's radio as a host (MELONDS_NIFI_LONG_PREAMBLE, MELONDS_NIFI_11B, MELONDS_NIFI_TX_POWER in dBm): all off by default,
    // which sends the board the same start command as before.
    u8 RadioOptions = 0, MaxTxPower = 0;
    // MELONDS_NIFI_CHANNEL (1-13): the board hosts on this channel whatever melonDS picks (its emulated scan hears no traffic, so it
    // takes channel 1). Beacons and probe responses say this channel; frames from the air reach melonDS as on its own. 0 = melonDS's.
    u8 ChannelOverride = 0;
    // MELONDS_NIFI_CMD_GAP (us, 0 = off): a CMD goes no sooner than this after the previous one. The 18:56 run on channel 13: in the
    // Download Station a retail DS answered 3% of CMDs sent under 3.25 ms after the previous one and 85-97% of those 3.5 ms or more
    // after, and melonDS's station sends its next CMD as soon as a reply is in.
    int CmdGapUs = 0;
    // MELONDS_NIFI_REPLY_TIME (us, 0 = off): a CMD's reply time (its body's first u16) raised to at least this on the air. A retail
    // DS fits its reply into CMD duration - 10 us when the duration field arrives (502 us with the real host's 0x0200), but into the
    // reply time alone with the board's CMDs, whose duration the radio overwrites: 262 us in the Download Station, 6 us to spare.
    int ReplyTimeUs = 0;
    // The Download Station's own settings (MELONDS_NIFI_STAGE2_EARLY_ACK, MELONDS_NIFI_STAGE2_ACK_DELAY in us, -1 = the early ACK's
    // own delay): both stages come from the same station, with the same beacons and CMDs, so the stage is told by the client. A
    // client whose previous session got at least kDownloadReplies replies (a Download Play download) and that joins again within
    // kStage2Window is in the Download Station. Under QueueLock.
    static constexpr u32 kDownloadReplies = 1000;
    static constexpr int kStage2WindowS = 600;
    bool Stage2EarlyAck = false;
    bool Stage2AckWithCmd = false; // MELONDS_NIFI_STAGE2_ACK_WITH_CMD: the Download Station's ACK queued with its CMD
    // MELONDS_NIFI_PPDU_VARIANT (1-7, the board's ppdu_hook.c change, sent with NIFI_HOST) and MELONDS_NIFI_STAGE2_PPDU=1 (the
    // Download Station's CMDs get it): the CMD duration experiment.
    int PpduVariant = 0;
    std::map<u16, u32> ReplyDurations;
    // melonDS's own MP ACKs (not sent; the board sends its own): how many said a client failed, i.e. melonDS's host did not take
    // the reply the bridge handed it. Reset with each status line.
    u32 MelonAcks = 0, MelonAcksFailed = 0;
    u16 MelonFailMasks = 0; // the replies' duration fields since the last status line (under QueueLock)
    bool Stage2Ppdu = false;
    int Stage2AckDelayUs = -1;
    int Stage2ReplyTimeUs = -1;
    // MELONDS_NIFI_STAGE2_CMD_DURATION: the Download Station CMDs' duration field on the air (-1 = melonDS's 0x0200). A probe: a
    // DS sizes its reply's duration from the CMD's (CMD duration - 10 - reply airtime) when it gets one, else from the reply time.
    int Stage2CmdDuration = -1;
    // MELONDS_NIFI_STAGE2_ACK_COUNT: the Download Station's own MP ACK count (10 us units), -1 = the same as Download Play's. A
    // test of whether the DS reads our ACKs at all: a count of 0x0FA0 (40 ms) should quiet a DS that does.
    int Stage2AckCount = -1;
    // MELONDS_NIFI_STAGE2_VTSF: in Download Station sessions, the clock's beacons get a vtsf (the Nintendo element's last-vblank
    // TSF, 64 us units) on the clock's TSF: as far before the beacon as melonDS's own vtsf was before melonDS's own TSF. Without it,
    // the 23:30 run's TSF - vtsf was 0.6-1.3 s and drifting (a retail host's: 13-30 ms), as the clock rewrites only the TSF.
    bool Stage2Vtsf = false;
    // MELONDS_NIFI_STAGE2_REPLY_GAP (us, 0 = off): in Download Station sessions a CMD goes no sooner than this after the last reply
    // came in. 19:02 and 23:45 runs: after an answered CMD the DS answered 2-25% of CMDs 0.5-2 ms after its reply, ~78% at
    // 3.5 ms, 85-95% at 4 ms and all at 4.5 ms+, and melonDS's station sends the next CMD as soon as the reply is in.
    int Stage2ReplyGapUs = 0;
    std::chrono::steady_clock::time_point LastReplyAt{}; // under QueueLock
    u32 Stage2Held = 0;
    double Stage2HeldMs = 0;
    std::atomic<bool> Stage2Now{false}; // Stage2Session, for the pacer thread
    u32 VtsfFixed = 0; // MELONDS_NIFI_STAGE2_REPLY_TIME: the Download Station's own ReplyTimeUs (0 = none), -1 = the same
    std::map<u64, u32> SessionReplies;
    std::map<u64, std::chrono::steady_clock::time_point> Downloaded;
    bool Stage2Session = false;
    bool LoggedStage2Ack = false;
    void ClientJoined(u64 client, const u8* mac);
    // MELONDS_NIFI_STAGE2_DECOY: in a Download Station session, from the client's first reply on, the board's host mode runs with
    // UDS_ESP32_NIFI_HOST_DECOY, so its radio sends no 802.11 ACKs for frames to the host's address (the DS's MP replies; a retail
    // host sends none, timed2.wmbcap). Joins need those ACKs (22:53 run: the DS resent every authentication and gave up), so a
    // client's authentication, deauthentication or disassociation puts the plain host mode back first. Download Play: untouched.
    bool Stage2Decoy = false;
    bool DecoyPending = false; // set under QueueLock by the first Download Station reply; acted on in OnRx under PortLock
    // MELONDS_NIFI_STAGE2_NO_11B: the same switch (first Download Station reply -> restart, any join or leave -> back), to the radio
    // without 802.11b (UDS_NIFI_RADIO_NO_11B), for its shorter interframe gap. 18:03 run: our ACK never starts sooner than 45 us
    // after the DS's reply (a retail host's: 28 us).
    bool Stage2No11b = false;
    bool Stage2Switched = false;
    u8 BaseRadioOptions = 0;
    u8 HostFlags = 0; // NIFI_HOST's flags for this host: 0, or UDS_ESP32_NIFI_HOST_DECOY once switched
    bool LoggedReplyTime = false;
    std::chrono::steady_clock::time_point LastCmdOut{};
    u32 CmdsHeld = 0;
    double CmdHeldMsTotal = 0;
    u8 AirChannel(u8 emulated) const { return ChannelOverride ? ChannelOverride : emulated; }
    static constexpr int LateReplyGraceUs = 2000;
    // The MP ACK's count: the time until the next CMD or beacon, in 10 us, for which a client sleeps. melonDS's own (a real
    // host's ~14 ms) had the retail DS asleep for most of the CMDs melonDS sends in bursts, a few ms apart; a short fixed one
    // keeps it awake, as pictochat-host's 0x54 does. MELONDS_NIFI_ACK_COUNT: a number, or "melonds" for melonDS's own.
    u16 AckCount = 0x0054;
    bool AckCountFromMelonDS = false;
    // Authentication answered by the bridge at once (MELONDS_NIFI_QUICK_AUTH, on unless 0): melonDS's own answer takes ~40 ms
    // (the emulated DS handles the request when it next runs), at the edge of what a retail DS waits for. The request still
    // goes to melonDS; its late answer to a client answered here is dropped.
    bool QuickAuth = true;
    std::map<u64, std::chrono::steady_clock::time_point> QuickAuthAt;
    // A quick-authenticated client's association request, held back from melonDS until melonDS has given its own
    // authentication answer: arriving first, it is a class 2 frame from a client melonDS hasn't authenticated, and melonDS
    // deauthenticates the DS (reason 6). Released a few ms after that answer, or after a second without one.
    struct HeldFrame
    {
        std::chrono::steady_clock::time_point heldAt, releaseAt;
        std::vector<u8> packet;
    };
    std::map<u64, HeldFrame> HeldAssoc;
    // The bridge's beacon clock (MELONDS_NIFI_BEACON_PACE: 1 always, 0 never; unset: Download Play beacons only). A joined
    // Download Play client sleeps until the next beacon its TSF predicts. melonDS's beacons carry a steady 205 TU of TSF
    // apart, but reach the air when the emulation gets to them: 200/215 ms apart in turn at full speed, and 273-390 ms apart
    // once a client joins, as each CMD holds the emulation until the board reports it (melonDS ran at 54-78%). The client
    // then lost the host (2026-11-28). So the bridge sends a beacon every interval on its own clock, with a TSF that
    // advances with it; melonDS's beacons only supply the content, queued (at most 2) so no advert snippet is skipped, the
    // last one repeated while melonDS is behind. A Platinum client, awake throughout, was fine with melonDS's own timing, and
    // a Union Room host hops channels, so other hosts keep it.
    int BeaconPace = -1;
    std::atomic<bool> PacingThisHost{false}; // this host's beacons are Download Play ones (set under PaceLock, read anywhere)
    bool ClockRunning = false;
    std::chrono::steady_clock::time_point ClockStart, LatestBeaconAt;
    u64 ClockTsf0 = 0;
    u32 ClockIntervalUs = 0;
    u64 ClockSlot = 0, ClockTicks = 0;
    unsigned BeaconsFromMelonDS = 0, BeaconRepeats = 0, BeaconsSkipped = 0;
    // No beacon on the clock in the AssocQuietMs after an association response: both first tries that failed on 2026-11-28
    // had a beacon go out 5 and 27 ms after it, before the DS's first reply; none of the three that worked did.
    std::chrono::steady_clock::time_point LastAssocAt;
    static constexpr int AssocQuietMs = 100;
    void NoteAssociation(); // takes PaceLock (callers may hold PortLock, never PaceLock)
    static constexpr int ClockLeadMs = 5;
    struct BeaconContent
    {
        u8 rate;
        std::vector<u8> mpdu;
    };
    std::deque<BeaconContent> BeaconQueue;
    BeaconContent LastSentBeacon;
    std::mutex PaceLock;
    std::condition_variable PaceCv;
    std::thread Pacer;
    void PacerLoop();
    bool PaceBeacon(const u8* mpdu, int length, u8 rate); // false: not on the clock, send it now
    // Association answered by the bridge at once too (MELONDS_NIFI_QUICK_ASSOC: 1 every host, 0 never; unset: Download Play
    // hosts). A Download Station in melonDS answers in 105-165 ms (a retail one in under 1 ms). With the beacons fixed, the
    // DS Download Play client joined after 137 and 160 ms answers but not after 165, and the downloaded HaxxStation client
    // after none (105, 138 ms): each then answered no CMD (2026-11-28). (Tried once before, at 0.2 ms, while the beacons still
    // lost the client, so that test showed nothing.) Platinum answers in 5 ms. The request still goes to melonDS; its late
    // answer is dropped. Per client: when it was answered, and the AID it was given.
    int QuickAssoc = -1;
    std::map<u64, std::pair<std::chrono::steady_clock::time_point, u16>> QuickAssocAt;
    void QuickAssociate(const u8* request);
    u16 MgmtSeq = 0;
    void QuickAuthenticate(const u8* request);
    int ReplyTimeoutMs = 30;
    std::string PortName;

    // Counters for the log.
    unsigned CmdsSent = 0, RepliesHeard = 0, RepliesMissed = 0, FramesIn = 0, FramesOut = 0;
    unsigned CmdTimeouts = 0, CmdsRefused = 0, LateReplies = 0, Exchanges = 0;
    double ExchangeMsTotal = 0, ExchangeMsMax = 0; // SendCmd to the board's report, since the last status line
    std::chrono::steady_clock::time_point LastReport;
};

}

#endif // ESP32MP_H
