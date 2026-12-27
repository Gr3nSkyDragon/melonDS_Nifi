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

#ifndef LDND_NL80211_RADIO_H
#define LDND_NL80211_RADIO_H

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <string>
#include <vector>

#include "ldnd-pipe.h"

namespace melonDS::Ldnd
{

// The USB Wi-Fi adapter in ldnd.exe's kernel, driven through nl80211 as Azahar-UDS's uds_real/nl80211_monitor.cpp drives it:
// - a monitor interface (nifimon0) hears everything on the channel and injects frames (radiotap, through an AF_PACKET socket);
// - an AP interface (nifiap0) with the emulated host's MAC, the ACK shell: the adapter's own MAC then acknowledges, within a
//   SIFS, the frames a DS sends to the host (authentication and association requests), which a DS gives up joining without.
//   Its beacon is melonDS's own (head and tail around the TIM mac80211 adds), sent by the adapter on its TSF: as a retail
//   host's are, and as the ESP32 board's TSF mode had to for Gen 5.
// The adapters ldnd drives (rtw88, mt76) take no active monitor (NL80211_MNTR_FLAG_ACTIVE: -EOPNOTSUPP on an AC1300 rtw88 one),
// hence the second interface. Both are tied to this connection's netlink socket, so ldnd's kernel removes them when it closes.
//
// Everything but Inject is called from one thread.
class Radio
{
public:
    // A frame the adapter heard, on ldnd's reader thread: the MPDU without radiotap and without FCS, its rate in 500 kbps units
    // (0: not reported), and whether the adapter flagged its FCS bad.
    using FrameHandler = std::function<void(const uint8_t* mpdu, size_t length, uint8_t rate, bool badFcs)>;

    Radio() = default;
    ~Radio();
    Radio(const Radio&) = delete;
    Radio& operator=(const Radio&) = delete;

    bool Open(const std::string& pipePath, uint8_t channel, FrameHandler handler);
    void Close();
    bool IsOpen() const { return Opened && Link.IsOpen(); }
    const std::string& Error() const { return LastError; }
    std::string Describe() const; // "wiphy 0 (wlan0, 8C:...)"

    // The monitor's channel (only while the AP is down: the AP's channel is the radio's).
    bool SetChannel(uint8_t channel);

    // The ACK shell, beaconing `beacon` (a whole beacon MPDU, without FCS) every interval it gives, on `channel`.
    bool StartAp(const uint8_t mac[6], uint8_t channel, const uint8_t* beacon, size_t length);
    // The next beacons' content; the interval stays the one the AP started with.
    bool UpdateBeacon(const uint8_t* beacon, size_t length);
    // The AP's basic rates 1 and 2 Mbps, a DS's only ones. rtl8xxxu acknowledges at 1 Mbps alone until it is told.
    bool SetDsBasicRates();
    void StopAp();
    bool ApUp() const { return ApStarted; }

    // A frame onto the air, from any thread: rate in 500 kbps units (2 or 4), noAck for group-addressed frames. The 802.11
    // sequence number is the frame's own.
    bool Inject(const uint8_t* mpdu, size_t length, uint8_t rate, bool noAck);

private:
    bool Fail(const std::string& why);
    bool GenlRequest(uint8_t cmd, const std::vector<uint8_t>& attrs, uint16_t flags, const char* what,
                     std::vector<std::vector<uint8_t>>* replies = nullptr, uint16_t family = 0);
    bool LinkSet(uint32_t ifindex, bool up, const char* what);
    struct Iface
    {
        uint32_t wiphy = 0, ifindex = 0, iftype = 0;
        std::string name;
        uint8_t mac[6] = {};
        bool haveMac = false;
    };
    bool ListIfaces(std::vector<Iface>& out);
    bool FindIface(const char* name, Iface& out);
    bool DeleteIface(uint32_t ifindex);
    bool CreateApIface(const uint8_t mac[6]);
    void OnPacket(const uint8_t* data, size_t length);

    Pipe Link;
    FrameHandler Handler;
    std::string LastError;
    bool Opened = false;
    uint32_t GenlSid = 0, RouteSid = 0, PacketSid = 0;
    uint32_t GenlPort = 0, RoutePort = 0;
    uint16_t Family = 0;
    uint32_t Seq = 0;
    uint32_t Wiphy = 0;
    std::string PhysName;
    uint8_t PhysMac[6] = {};
    uint32_t MonIndex = 0, ApIndex = 0;
    uint8_t ApMac[6] = {};
    uint16_t ApInterval = 100;
    bool ApIfaceUp = false;
    std::atomic<bool> ApStarted{false};
};

}

#endif // LDND_NL80211_RADIO_H
