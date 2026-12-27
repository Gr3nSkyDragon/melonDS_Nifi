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

#include "nl80211-radio.h"

#include <cstdio>
#include <cstring>

namespace melonDS::Ldnd
{

namespace
{

// Linux's numbers: ldnd's kernel is Linux.
constexpr int kAfNetlink = 16;
constexpr int kAfPacket = 17;
constexpr int kSockRaw = 3;
constexpr int kSockDgram = 2;
constexpr int kNetlinkRoute = 0;
constexpr int kNetlinkGeneric = 16;
constexpr int kEthPAllNetOrder = 0x0300; // htons(ETH_P_ALL): socket() takes it as given

constexpr uint16_t kNlmFRequest = 0x0001, kNlmFMulti = 0x0002, kNlmFAck = 0x0004, kNlmFDump = 0x0300;
constexpr uint16_t kNlmsgError = 2, kNlmsgDone = 3;
constexpr uint16_t kNlaFNested = 0x8000;
constexpr uint16_t kGenlIdCtrl = 0x10;
constexpr uint8_t kCtrlCmdGetFamily = 3;
constexpr uint16_t kCtrlAttrFamilyId = 1, kCtrlAttrFamilyName = 2;
constexpr uint16_t kRtmNewLink = 16;
constexpr uint32_t kIffUp = 1;

constexpr uint8_t kCmdGetInterface = 5, kCmdNewInterface = 7, kCmdDelInterface = 8, kCmdSetBeacon = 14, kCmdStartAp = 15,
                  kCmdStopAp = 16, kCmdSetBss = 25, kCmdSetChannel = 65;
constexpr uint16_t kAttrWiphy = 1, kAttrIfIndex = 3, kAttrIfName = 4, kAttrIfType = 5, kAttrMac = 6, kAttrBeaconInterval = 12,
                   kAttrDtimPeriod = 13, kAttrBeaconHead = 14, kAttrBeaconTail = 15, kAttrMntrFlags = 23, kAttrBssBasicRates = 36, kAttrWiphyFreq = 38,
                   kAttrSsid = 52, kAttrAuthType = 53, kAttrSocketOwner = 204;
constexpr uint32_t kIfTypeAp = 3, kIfTypeMonitor = 6;
constexpr uint16_t kMntrFlagOtherBss = 4;

constexpr char kMonitorName[] = "nifimon0";
constexpr char kApName[] = "nifiap0";
constexpr int kNetlinkTimeoutMs = 3000;

uint16_t U16(const uint8_t* p) { return p[0] | (p[1] << 8); }
uint32_t U32(const uint8_t* p) { return p[0] | (p[1] << 8) | (p[2] << 16) | ((uint32_t)p[3] << 24); }

void Put16(std::vector<uint8_t>& out, uint16_t v)
{
    out.push_back((uint8_t)v);
    out.push_back((uint8_t)(v >> 8));
}

void Put32(std::vector<uint8_t>& out, uint32_t v)
{
    Put16(out, (uint16_t)v);
    Put16(out, (uint16_t)(v >> 16));
}

void Attr(std::vector<uint8_t>& out, uint16_t type, const void* data, size_t size)
{
    Put16(out, (uint16_t)(4 + size));
    Put16(out, type);
    if (size) out.insert(out.end(), (const uint8_t*)data, (const uint8_t*)data + size);
    while (out.size() & 3) out.push_back(0);
}

void Attr32(std::vector<uint8_t>& out, uint16_t type, uint32_t v)
{
    uint8_t b[4] = {(uint8_t)v, (uint8_t)(v >> 8), (uint8_t)(v >> 16), (uint8_t)(v >> 24)};
    Attr(out, type, b, 4);
}

std::vector<uint8_t> SockaddrNl()
{
    std::vector<uint8_t> a;
    Put16(a, kAfNetlink);
    Put16(a, 0);
    Put32(a, 0);
    Put32(a, 0);
    return a;
}

std::vector<uint8_t> SockaddrLl(uint32_t ifindex)
{
    std::vector<uint8_t> a(20, 0);
    a[0] = (uint8_t)kAfPacket;
    a[2] = 0x00; // sll_protocol: ETH_P_ALL, network order
    a[3] = 0x03;
    a[4] = (uint8_t)ifindex;
    a[5] = (uint8_t)(ifindex >> 8);
    a[6] = (uint8_t)(ifindex >> 16);
    a[7] = (uint8_t)(ifindex >> 24);
    return a;
}

uint32_t Frequency(uint8_t channel)
{
    return channel == 14 ? 2484 : 2407 + 5u * channel;
}

const char* ErrnoName(int e)
{
    switch (-e)
    {
    case 1: return "EPERM";
    case 12: return "ENOMEM";
    case 16: return "EBUSY";
    case 19: return "ENODEV";
    case 22: return "EINVAL";
    case 34: return "ERANGE";
    case 95: return "EOPNOTSUPP";
    case 114: return "EALREADY";
    case 67: return "ENOLINK";
    default: return "";
    }
}

std::string MacText(const uint8_t* m)
{
    char s[18];
    std::snprintf(s, sizeof(s), "%02X:%02X:%02X:%02X:%02X:%02X", m[0], m[1], m[2], m[3], m[4], m[5]);
    return s;
}

// melonDS's beacon split for NL80211_ATTR_BEACON_HEAD/_TAIL: mac80211 puts its own TIM between them. The rest goes out as it is.
struct BeaconParts
{
    std::vector<uint8_t> head, tail, ssid;
    uint16_t interval = 100;
    uint8_t dtim = 1;
};

bool SplitBeacon(const uint8_t* b, size_t length, BeaconParts& out)
{
    if (length < 36) return false;
    out.head.assign(b, b + 36);
    out.head[22] = out.head[23] = 0; // the sequence number: mac80211's
    out.interval = U16(b + 32);
    out.tail.clear();
    out.ssid.clear();
    bool tim = false;
    for (size_t at = 36; at + 2 <= length;)
    {
        const uint8_t id = b[at], len = b[at + 1];
        if (at + 2 + len > length) break;
        if (id == 0 && len) out.ssid.assign(b + at + 2, b + at + 2 + len);
        if (id == 5 && !tim)
        {
            tim = true;
            if (len >= 2 && b[at + 3]) out.dtim = b[at + 3];
        }
        else if (tim)
            out.tail.insert(out.tail.end(), b + at, b + at + 2 + len);
        else
            out.head.insert(out.head.end(), b + at, b + at + 2 + len);
        at += 2 + len;
    }
    // cfg80211 wants an SSID for an AP, though the beacon's own element is what goes on the air.
    bool blank = true;
    for (uint8_t c : out.ssid) blank &= c == 0;
    if (out.ssid.empty() || blank) out.ssid.assign({'m', 'e', 'l', 'o', 'n', 'D', 'S'});
    if (out.interval < 10 || out.interval > 10000) out.interval = 100;
    return true;
}

}

Radio::~Radio()
{
    Close();
}

bool Radio::Fail(const std::string& why)
{
    LastError = why;
    if (!Link.Error().empty() && !Link.IsOpen() && why.find(Link.Error()) == std::string::npos) LastError += " (" + Link.Error() + ")";
    return false;
}

std::string Radio::Describe() const
{
    return "wiphy " + std::to_string(Wiphy) + " (" + PhysName + ", " + MacText(PhysMac) + ")";
}

bool Radio::GenlRequest(uint8_t cmd, const std::vector<uint8_t>& attrs, uint16_t flags, const char* what,
                        std::vector<std::vector<uint8_t>>* replies, uint16_t family)
{
    // flags: kNlmFDump for a dump; with no flags and `replies`, a get answered by one message; otherwise acknowledged.
    // family 0: nl80211.
    const uint32_t seq = ++Seq;
    if (!family) family = Family;
    const uint16_t nlflags = (uint16_t)(kNlmFRequest | flags | ((flags || replies) ? 0 : kNlmFAck));
    std::vector<uint8_t> msg;
    Put32(msg, (uint32_t)(16 + 4 + attrs.size()));
    Put16(msg, family);
    Put16(msg, nlflags);
    Put32(msg, seq);
    Put32(msg, GenlPort);
    msg.push_back(cmd);
    msg.push_back(1); // version
    Put16(msg, 0);
    msg.insert(msg.end(), attrs.begin(), attrs.end());
    if (!Link.SendTo(GenlSid, msg.data(), msg.size())) return Fail(std::string(what) + ": the pipe to ldnd failed");

    for (;;)
    {
        std::vector<uint8_t> data;
        if (!Link.TakeData(GenlSid, data, kNetlinkTimeoutMs)) return Fail(std::string(what) + ": " + Link.Error());
        for (size_t at = 0; at + 16 <= data.size();)
        {
            const uint32_t len = U32(&data[at]);
            if (len < 16 || at + len > data.size()) break;
            const uint16_t type = U16(&data[at + 4]), mflags = U16(&data[at + 6]);
            const uint32_t mseq = U32(&data[at + 8]);
            const uint8_t* payload = &data[at + 16];
            const size_t plen = len - 16;
            at += (len + 3) & ~3u;
            if (mseq != seq) continue;
            if (type == kNlmsgError)
            {
                const int error = plen >= 4 ? (int)U32(payload) : -1;
                if (error == 0) return true;
                char text[160];
                std::snprintf(text, sizeof(text), "%s: netlink error %d %s", what, error, ErrnoName(error));
                return Fail(text);
            }
            if (type == kNlmsgDone) return true;
            if (replies) replies->emplace_back(payload, payload + plen);
            if (!(mflags & kNlmFMulti) && !(flags & kNlmFDump)) return true;
        }
    }
}

bool Radio::LinkSet(uint32_t ifindex, bool up, const char* what)
{
    const uint32_t seq = ++Seq;
    std::vector<uint8_t> msg;
    Put32(msg, 16 + 16);
    Put16(msg, kRtmNewLink);
    Put16(msg, kNlmFRequest | kNlmFAck);
    Put32(msg, seq);
    Put32(msg, RoutePort);
    msg.push_back(0); // ifi_family
    msg.push_back(0);
    Put16(msg, 0);       // ifi_type
    Put32(msg, ifindex); // ifi_index
    Put32(msg, up ? kIffUp : 0);
    Put32(msg, kIffUp); // ifi_change
    if (!Link.SendTo(RouteSid, msg.data(), msg.size())) return Fail(std::string(what) + ": the pipe to ldnd failed");
    for (;;)
    {
        std::vector<uint8_t> data;
        if (!Link.TakeData(RouteSid, data, kNetlinkTimeoutMs)) return Fail(std::string(what) + ": " + Link.Error());
        for (size_t at = 0; at + 16 <= data.size();)
        {
            const uint32_t len = U32(&data[at]);
            if (len < 16 || at + len > data.size()) break;
            const uint16_t type = U16(&data[at + 4]);
            const uint32_t mseq = U32(&data[at + 8]);
            const int error = (type == kNlmsgError && len >= 20) ? (int)U32(&data[at + 16]) : 0;
            at += (len + 3) & ~3u;
            if (mseq != seq || type != kNlmsgError) continue;
            if (error == 0) return true;
            char text[160];
            std::snprintf(text, sizeof(text), "%s: netlink error %d %s", what, error, ErrnoName(error));
            return Fail(text);
        }
    }
}

bool Radio::ListIfaces(std::vector<Iface>& out)
{
    std::vector<std::vector<uint8_t>> replies;
    if (!GenlRequest(kCmdGetInterface, {}, kNlmFDump, "listing the adapter's interfaces", &replies)) return false;
    out.clear();
    for (const auto& r : replies)
    {
        Iface info;
        for (size_t at = 4; at + 4 <= r.size();)
        {
            const uint16_t len = U16(&r[at]), type = U16(&r[at + 2]) & 0x3FFF;
            if (len < 4 || at + len > r.size()) break;
            const uint8_t* v = &r[at + 4];
            const size_t vlen = len - 4;
            if (type == kAttrWiphy && vlen >= 4) info.wiphy = U32(v);
            else if (type == kAttrIfIndex && vlen >= 4) info.ifindex = U32(v);
            else if (type == kAttrIfType && vlen >= 4) info.iftype = U32(v);
            else if (type == kAttrIfName && vlen) info.name.assign((const char*)v, strnlen((const char*)v, vlen));
            else if (type == kAttrMac && vlen >= 6)
            {
                std::memcpy(info.mac, v, 6);
                info.haveMac = true;
            }
            at += (len + 3) & ~3u;
        }
        if (info.ifindex) out.push_back(info);
    }
    return true;
}

bool Radio::FindIface(const char* name, Iface& out)
{
    std::vector<Iface> all;
    if (!ListIfaces(all)) return false;
    for (const auto& i : all)
        if (i.name == name)
        {
            out = i;
            return true;
        }
    return Fail(std::string("ldnd's kernel made no ") + name);
}

bool Radio::DeleteIface(uint32_t ifindex)
{
    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrIfIndex, ifindex);
    return GenlRequest(kCmdDelInterface, attrs, 0, "removing an interface");
}

bool Radio::Open(const std::string& pipePath, uint8_t channel, FrameHandler handler)
{
    Close();
    LastError.clear();
    if (!Link.Open(pipePath)) return Fail(Link.Error());
    Handler = std::move(handler);

    std::vector<uint8_t> name;
    if (!Link.Socket(kAfNetlink, kSockDgram, kNetlinkGeneric, GenlSid) || !Link.Bind(GenlSid, SockaddrNl()) ||
        !Link.GetSockName(GenlSid, name) || name.size() < 8 || !Link.Start(GenlSid))
        return Fail("a generic netlink socket in ldnd: " + Link.Error() + " (is this the legacy ldnd.exe 0.0.5, not ldnrs?)");
    GenlPort = U32(&name[4]);
    if (!Link.Socket(kAfNetlink, kSockDgram, kNetlinkRoute, RouteSid) || !Link.Bind(RouteSid, SockaddrNl()) ||
        !Link.GetSockName(RouteSid, name) || name.size() < 8 || !Link.Start(RouteSid))
        return Fail("a route netlink socket in ldnd: " + Link.Error());
    RoutePort = U32(&name[4]);

    std::vector<uint8_t> attrs;
    Attr(attrs, kCtrlAttrFamilyName, "nl80211", 8);
    std::vector<std::vector<uint8_t>> replies;
    if (!GenlRequest(kCtrlCmdGetFamily, attrs, 0, "finding nl80211", &replies, kGenlIdCtrl)) return false;
    Family = 0;
    for (const auto& r : replies)
        for (size_t at = 4; at + 4 <= r.size();)
        {
            const uint16_t len = U16(&r[at]), type = U16(&r[at + 2]) & 0x3FFF;
            if (len < 4 || at + len > r.size()) break;
            if (type == kCtrlAttrFamilyId && len >= 6) Family = U16(&r[at + 4]);
            at += (len + 3) & ~3u;
        }
    if (!Family) return Fail("ldnd's kernel has no nl80211");

    std::vector<Iface> ifaces;
    if (!ListIfaces(ifaces)) return false;
    const Iface* phys = nullptr;
    for (const auto& i : ifaces)
    {
        if (i.name == kMonitorName || i.name == kApName)
        {
            // Left by a melonDS that did not close cleanly.
            if (!DeleteIface(i.ifindex)) return false;
            continue;
        }
        if (!phys && i.iftype != kIfTypeMonitor) phys = &i;
    }
    if (!phys)
        return Fail("ldnd has no Wi-Fi adapter (plug it in, bind it to WinUSB with Zadig, and start ldnd.exe with "
                    "--usb VID:PID --firmware <linux-firmware folder>)");
    Wiphy = phys->wiphy;
    PhysName = phys->name;
    std::memcpy(PhysMac, phys->mac, 6);
    const uint32_t physIndex = phys->ifindex;

    attrs.clear();
    Attr32(attrs, kAttrWiphy, Wiphy);
    Attr(attrs, kAttrIfName, kMonitorName, sizeof(kMonitorName));
    Attr32(attrs, kAttrIfType, kIfTypeMonitor);
    std::vector<uint8_t> flags;
    Attr(flags, kMntrFlagOtherBss, nullptr, 0);
    Attr(attrs, kAttrMntrFlags | kNlaFNested, flags.data(), flags.size());
    Attr(attrs, kAttrSocketOwner, nullptr, 0);
    if (!GenlRequest(kCmdNewInterface, attrs, 0, "making the monitor interface")) return false;
    Iface mon;
    if (!FindIface(kMonitorName, mon)) return false;
    MonIndex = mon.ifindex;
    if (!LinkSet(MonIndex, true, "bringing the monitor interface up")) return false;
    Opened = true;
    if (!SetChannel(channel))
    {
        // The adapter's own interface up (ldnd's LDN side, say) keeps the monitor off other channels: put it down and try again.
        if (LastError.find("EBUSY") == std::string::npos || !LinkSet(physIndex, false, "bringing the adapter's interface down") ||
            !SetChannel(channel))
        {
            Opened = false;
            return false;
        }
    }

    if (!Link.Socket(kAfPacket, kSockRaw, kEthPAllNetOrder, PacketSid) || !Link.Bind(PacketSid, SockaddrLl(MonIndex)))
    {
        Opened = false;
        return Fail("a packet socket on the monitor interface: " + Link.Error());
    }
    Link.SetDataHandler(PacketSid, [this](const uint8_t* data, size_t length) { OnPacket(data, length); });
    if (!Link.Start(PacketSid))
    {
        Opened = false;
        return Fail("starting the packet socket: " + Link.Error());
    }
    return true;
}

void Radio::Close()
{
    if (Link.IsOpen())
    {
        StopAp();
        if (ApIndex) DeleteIface(ApIndex);
        if (MonIndex) DeleteIface(MonIndex);
        if (PacketSid) Link.CloseSocket(PacketSid);
        if (RouteSid) Link.CloseSocket(RouteSid);
        if (GenlSid) Link.CloseSocket(GenlSid);
    }
    Link.Close();
    Opened = false;
    ApStarted = false;
    ApIfaceUp = false;
    GenlSid = RouteSid = PacketSid = 0;
    MonIndex = ApIndex = 0;
    Seq = 0;
}

bool Radio::SetChannel(uint8_t channel)
{
    if (!Opened) return false;
    if (channel < 1 || channel > 14) return Fail("channel " + std::to_string(channel) + " is not a 2.4 GHz channel");
    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrIfIndex, MonIndex);
    Attr32(attrs, kAttrWiphyFreq, Frequency(channel));
    return GenlRequest(kCmdSetChannel, attrs, 0, "setting the channel");
}

bool Radio::CreateApIface(const uint8_t mac[6])
{
    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrWiphy, Wiphy);
    Attr(attrs, kAttrIfName, kApName, sizeof(kApName));
    Attr32(attrs, kAttrIfType, kIfTypeAp);
    Attr(attrs, kAttrMac, mac, 6);
    Attr(attrs, kAttrSocketOwner, nullptr, 0);
    if (!GenlRequest(kCmdNewInterface, attrs, 0, "making the ACK shell's AP interface")) return false;
    Iface ap;
    if (!FindIface(kApName, ap)) return false;
    ApIndex = ap.ifindex;
    std::memcpy(ApMac, mac, 6);
    if (ap.haveMac && std::memcmp(ap.mac, mac, 6) != 0)
        return Fail("the AP interface took " + MacText(ap.mac) + ", not the host's " + MacText(mac));
    return true;
}

bool Radio::StartAp(const uint8_t mac[6], uint8_t channel, const uint8_t* beacon, size_t length)
{
    if (!Opened) return false;
    BeaconParts parts;
    if (!SplitBeacon(beacon, length, parts)) return Fail("melonDS's beacon is too short");
    StopAp();
    if (ApIndex && std::memcmp(ApMac, mac, 6) != 0)
    {
        DeleteIface(ApIndex);
        ApIndex = 0;
    }
    if (!ApIndex && !CreateApIface(mac)) return false;
    if (!LinkSet(ApIndex, true, "bringing the AP interface up")) return false;
    ApIfaceUp = true;

    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrIfIndex, ApIndex);
    Attr32(attrs, kAttrWiphyFreq, Frequency(channel));
    Attr32(attrs, kAttrBeaconInterval, parts.interval);
    Attr32(attrs, kAttrDtimPeriod, parts.dtim);
    Attr(attrs, kAttrBeaconHead, parts.head.data(), parts.head.size());
    Attr(attrs, kAttrBeaconTail, parts.tail.data(), parts.tail.size());
    Attr(attrs, kAttrSsid, parts.ssid.data(), parts.ssid.size());
    Attr32(attrs, kAttrAuthType, 0); // open system
    Attr(attrs, kAttrSocketOwner, nullptr, 0);
    if (!GenlRequest(kCmdStartAp, attrs, 0, "starting the ACK shell (START_AP)"))
    {
        const std::string why = LastError;
        LinkSet(ApIndex, false, "bringing the AP interface down");
        ApIfaceUp = false;
        LastError = why;
        return false;
    }
    ApInterval = parts.interval;
    ApStarted = true;
    return true;
}

bool Radio::SetDsBasicRates()
{
    if (!ApStarted) return false;
    const uint8_t rates[2] = {2, 4}; // 500 kbps units
    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrIfIndex, ApIndex);
    Attr(attrs, kAttrBssBasicRates, rates, sizeof(rates));
    return GenlRequest(kCmdSetBss, attrs, 0, "setting the basic rates (SET_BSS)");
}

bool Radio::UpdateBeacon(const uint8_t* beacon, size_t length)
{
    if (!ApStarted) return false;
    BeaconParts parts;
    if (!SplitBeacon(beacon, length, parts)) return Fail("melonDS's beacon is too short");
    parts.head[32] = (uint8_t)ApInterval;
    parts.head[33] = (uint8_t)(ApInterval >> 8);
    std::vector<uint8_t> attrs;
    Attr32(attrs, kAttrIfIndex, ApIndex);
    Attr(attrs, kAttrBeaconHead, parts.head.data(), parts.head.size());
    Attr(attrs, kAttrBeaconTail, parts.tail.data(), parts.tail.size());
    return GenlRequest(kCmdSetBeacon, attrs, 0, "updating the beacon (SET_BEACON)");
}

void Radio::StopAp()
{
    if (ApStarted)
    {
        std::vector<uint8_t> attrs;
        Attr32(attrs, kAttrIfIndex, ApIndex);
        GenlRequest(kCmdStopAp, attrs, 0, "stopping the ACK shell (STOP_AP)");
        ApStarted = false;
    }
    // Down too: while an AP interface is up, the monitor cannot change channel (cfg80211 says EBUSY).
    if (ApIfaceUp)
    {
        LinkSet(ApIndex, false, "bringing the AP interface down");
        ApIfaceUp = false;
    }
}

bool Radio::Inject(const uint8_t* mpdu, size_t length, uint8_t rate, bool noAck)
{
    if (!Opened || !PacketSid) return false;
    // radiotap: rate (bit 2), then TX flags (bit 15) 2-aligned. NOSEQNO keeps melonDS's sequence numbers; NOACK for group frames,
    // which nothing acknowledges (rtw88 waits for a TX report otherwise).
    uint8_t packet[12 + 2400];
    if (length > 2400) return false;
    const uint16_t txFlags = (uint16_t)(0x0010 | (noAck ? 0x0008 : 0));
    const uint32_t present = (1u << 2) | (1u << 15);
    packet[0] = 0;
    packet[1] = 0;
    packet[2] = 12;
    packet[3] = 0;
    packet[4] = (uint8_t)present;
    packet[5] = (uint8_t)(present >> 8);
    packet[6] = (uint8_t)(present >> 16);
    packet[7] = (uint8_t)(present >> 24);
    packet[8] = rate ? rate : 2;
    packet[9] = 0;
    packet[10] = (uint8_t)txFlags;
    packet[11] = (uint8_t)(txFlags >> 8);
    std::memcpy(packet + 12, mpdu, length);
    return Link.SendTo(PacketSid, packet, 12 + length);
}

void Radio::OnPacket(const uint8_t* p, size_t length)
{
    if (length < 8 || p[0] != 0) return;
    const size_t rtLength = U16(p + 2);
    if (rtLength < 8 || rtLength > length) return;
    size_t at = 4;
    const uint32_t present = U32(p + 4);
    for (uint32_t word = present; word & 0x80000000u;)
    {
        at += 4;
        if (at + 4 > rtLength) return;
        word = U32(p + at);
    }
    at += 4;
    // TX flags: a TX status mac80211 reports to monitors, i.e. a frame of ours.
    if (present & (1u << 15)) return;
    uint8_t flags = 0, rate = 0;
    if (present & (1u << 0)) at = ((at + 7) & ~(size_t)7) + 8; // TSFT
    if (present & (1u << 1))
    {
        if (at < rtLength) flags = p[at];
        at++;
    }
    if (present & (1u << 2))
    {
        if (at < rtLength) rate = p[at];
        at++;
    }
    const uint8_t* mpdu = p + rtLength;
    size_t mpduLength = length - rtLength;
    if (flags & 0x10) // FCS at the end
    {
        if (mpduLength < 4) return;
        mpduLength -= 4;
    }
    if (mpduLength < 10) return;
    if (Handler) Handler(mpdu, mpduLength, rate, (flags & 0x40) != 0);
}

}
