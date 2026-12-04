// SPDX-License-Identifier: AGPL-3.0-only
//
// Nixani Engine: a Remote Play engine for PS4 / PS5 consoles, built on chiaki-ng's libchiaki.
//
// It finds consoles, links with them, wakes them and runs the Remote Play session (on the local
// network or through PSN), and hands everything to the program that started it as plain messages
// on its standard output: compressed video frames, decoded audio, haptics, console events. It takes
// commands and controller states on its standard input. It decodes no video and draws nothing.
// The messages are described in PROTOCOL.md and protocol/nxe_protocol.h.
//
// This program is free software: you can redistribute it and/or modify it under the terms of the
// GNU Affero General Public License version 3 as published by the Free Software Foundation.
// It is distributed WITHOUT ANY WARRANTY. See LICENSE.

#include "../protocol/nxe_protocol.h"

#include <chiaki/base64.h>
#include <chiaki/common.h>
#include <chiaki/controller.h>
#include <chiaki/discoveryservice.h>
#include <chiaki/log.h>
#include <chiaki/opusdecoder.h>
#include <chiaki/opusencoder.h>
#include <chiaki/orientation.h>
#include <chiaki/regist.h>
#include <chiaki/remote/holepunch.h>
#include <chiaki/remote/rudp.h>
#include <chiaki/session.h>
#include <chiaki/videoreceiver.h>

#include <WinSock2.h>
#include <WS2tcpip.h>
#include <Windows.h>
#include <avrt.h>
#include <iphlpapi.h>
#include <qos2.h> // types only: qwave.dll is loaded when packet priority is asked for

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cstdarg>
#include <cstdio>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#ifndef NXE_VERSION
#define NXE_VERSION "0.0.0"
#endif

// Numbers that cross into libchiaki through the changed copies of its files (see CMakeLists.txt):
// the minimum bitrate written into the stream request, the target bitrate the console last named, how
// often a socket woke up with nothing to read, and why a link or a PSN link failed.
extern "C" {
extern unsigned int nxe_min_bandwidth_kbps;
extern unsigned int nxe_console_target_bitrate;
extern unsigned long nxe_spurious_wakeups;
extern int nxe_inject_wouldblock;
extern int nxe_psn_regist_timed_out;
extern int nxe_regist_stage;
extern unsigned int nxe_regist_http;
extern unsigned int nxe_regist_reason;
extern int nxe_regist_search_sent;
extern int nxe_regist_last_wsa;
int nxe_stun_address_is_private(const char *address);
}

namespace {

using nxe::Msg;
using nxe::Reader;
using nxe::Writer;

// ------------------------------------------------------------------------------------------------
// Output: every thread sends whole frames through here.

HANDLE gOut = INVALID_HANDLE_VALUE;
std::mutex gOutMutex;
ChiakiLog gLog{};
bool gLogToStdout = false; // --selftest: log lines go to the console window, there is no client

void Send(Writer &w)
{
	const std::vector<uint8_t> &frame = w.frame();
	std::lock_guard lock(gOutMutex);
	if(gOut == INVALID_HANDLE_VALUE)
		return; // --selftest: no client to send to
	size_t done = 0;
	while(done < frame.size())
	{
		DWORD n = 0;
		if(!WriteFile(gOut, frame.data() + done, static_cast<DWORD>(frame.size() - done), &n, nullptr) || n == 0)
			ExitProcess(0); // the client is gone
		done += n;
	}
}

void Send(Msg type)
{
	Writer w(type);
	Send(w);
}

enum LogLevel : uint8_t { kError = 0, kWarning = 1, kInfo = 2, kDebug = 3 };

void Log(LogLevel level, const char *fmt, ...)
{
	char text[2048];
	va_list args;
	va_start(args, fmt);
	vsnprintf(text, sizeof(text), fmt, args);
	va_end(args);
	if(gLogToStdout)
	{
		std::printf("log  %s\n", text);
		return;
	}
	Writer w(Msg::Log);
	w.u8(level).str(text);
	Send(w);
}

// The console answered the Ctrl login with a state libchiaki does not know (it knows 0 success, 1 PIN wrong). Seen as 0x2
// (issue 013, chiaki issues 61 / 307, chiaki-ng 424): no session id follows and the session fails ~40 s later as
// "Unknown". Only read here, to give that end its own code; how the session runs is not changed.
std::atomic<bool> gLoginRefused{false};

void OnChiakiLog(ChiakiLogLevel level, const char *msg, void *)
{
	if(msg && std::strstr(msg, "Ctrl received Login message with state:"))
		gLoginRefused = true;
	if(gLogToStdout)
	{
		std::printf("log  [chiaki] %s\n", msg);
		return;
	}
	Writer w(Msg::Log);
	w.u8(level == CHIAKI_LOG_ERROR ? kError : level == CHIAKI_LOG_WARNING ? kWarning : level == CHIAKI_LOG_INFO ? kInfo : kDebug);
	w.str(std::string("[chiaki] ") + msg);
	Send(w);
}

int64_t Qpc()
{
	LARGE_INTEGER v;
	QueryPerformanceCounter(&v);
	return v.QuadPart;
}

// The receive thread carries the video and audio to the client: give it MMCSS "Games" scheduling
// (once per thread).
void BoostCurrentThread()
{
	thread_local bool boosted = false;
	if(boosted)
		return;
	boosted = true;
	DWORD task = 0;
	AvSetMmThreadCharacteristicsW(L"Games", &task);
	SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_HIGHEST);
}

// ------------------------------------------------------------------------------------------------
// Discovery and wake-up

ChiakiDiscoveryService gDiscovery{};
bool gDiscoveryRunning = false;
std::mutex gDiscoveryMutex;              // DiscoveryStart / Stop come from the command thread, a rebuild from the network watcher
std::vector<std::string> gDiscoveryExtra; // consoles' last addresses, searched directly as well (DiscoveryStart, protocol 5)
std::string gDiscoverySubnets;            // what the search was last built from, to see whether a network change matters

// Developer runs: NXE_NET_SANDBOX=1 keeps every discovery and wake packet on this PC (addresses in
// 127.0.0.0/8 only), so tests can run against a stand-in console without sending anything to the network.
bool NetSandbox()
{
	static const bool on = [] {
		char v[8] = {};
		return GetEnvironmentVariableA("NXE_NET_SANDBOX", v, sizeof(v)) > 0 && v[0] == '1';
	}();
	return on;
}

bool ParseIpv4(const std::string &text, in_addr &out)
{
	return !text.empty() && inet_pton(AF_INET, text.c_str(), &out) == 1;
}

bool IsLoopback(const std::string &text)
{
	in_addr a{};
	return ParseIpv4(text, a) && (ntohl(a.s_addr) >> 24) == 127;
}

std::string Ipv4Text(in_addr a)
{
	char s[INET_ADDRSTRLEN] = {};
	inet_ntop(AF_INET, &a, s, sizeof(s));
	return s;
}

std::string Narrow(const wchar_t *w)
{
	if(!w)
		return {};
	const int n = WideCharToMultiByte(CP_UTF8, 0, w, -1, nullptr, 0, nullptr, nullptr);
	std::string s(static_cast<size_t>(n > 0 ? n - 1 : 0), '\0');
	WideCharToMultiByte(CP_UTF8, 0, w, -1, s.data(), n, nullptr, nullptr);
	return s;
}

// A local network this PC is on: an up Ethernet or Wi-Fi adapter with an IPv4 address.
struct Subnet {
	std::string adapter; // Windows' name for it ("Wi-Fi")
	in_addr address{}, mask{}, broadcast{};
};

// Adapter names and descriptions that belong to VPN software (its traffic leaves through a tunnel).
bool LooksLikeVpn(const std::string &nameAndDescription, ULONG ifType)
{
	if(ifType == IF_TYPE_PPP || ifType == IF_TYPE_TUNNEL || ifType == IF_TYPE_PROP_VIRTUAL)
		return true;
	std::string s = nameAndDescription;
	std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
	for(const char *w : {"vpn", "wireguard", "wintun", "tap-windows", "tap adapter", "openvpn", "nordlynx", "tailscale", "zerotier", "proton", "expressvpn",
	                     "mullvad", "fortinet", "anyconnect", "globalprotect", "hamachi", "radmin"})
		if(s.find(w) != std::string::npos)
			return true;
	return false;
}

// The local networks to search, and (for the log) the up adapters that are left out.
std::vector<Subnet> LocalSubnets(std::vector<std::string> *leftOut = nullptr)
{
	std::vector<Subnet> out;
	ULONG size = 16 * 1024;
	std::vector<uint8_t> buf(size);
	const ULONG flags = GAA_FLAG_SKIP_ANYCAST | GAA_FLAG_SKIP_MULTICAST | GAA_FLAG_SKIP_DNS_SERVER;
	ULONG r = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data()), &size);
	if(r == ERROR_BUFFER_OVERFLOW)
	{
		buf.resize(size);
		r = GetAdaptersAddresses(AF_INET, flags, nullptr, reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data()), &size);
	}
	if(r != NO_ERROR)
		return out;
	for(auto *a = reinterpret_cast<IP_ADAPTER_ADDRESSES *>(buf.data()); a; a = a->Next)
	{
		if(a->OperStatus != IfOperStatusUp || a->IfType == IF_TYPE_SOFTWARE_LOOPBACK)
			continue;
		const std::string name = Narrow(a->FriendlyName);
		const bool lan = a->IfType == IF_TYPE_ETHERNET_CSMACD || a->IfType == IF_TYPE_IEEE80211;
		const bool vpn = LooksLikeVpn(name + " " + Narrow(a->Description), a->IfType);
		if(!lan || vpn)
		{
			if(leftOut)
				leftOut->push_back("'" + name + "'" + (vpn ? " (VPN)" : " (type " + std::to_string(a->IfType) + ")"));
			continue;
		}
		for(auto *u = a->FirstUnicastAddress; u; u = u->Next)
		{
			if(!u->Address.lpSockaddr || u->Address.lpSockaddr->sa_family != AF_INET || u->OnLinkPrefixLength > 32)
				continue;
			Subnet s;
			s.adapter = name;
			s.address = reinterpret_cast<sockaddr_in *>(u->Address.lpSockaddr)->sin_addr;
			if(s.address.s_addr == 0)
				continue;
			const uint32_t mask = u->OnLinkPrefixLength == 0 ? 0 : 0xFFFFFFFFu << (32 - u->OnLinkPrefixLength);
			s.mask.s_addr = htonl(mask);
			s.broadcast.s_addr = s.address.s_addr | ~s.mask.s_addr;
			out.push_back(s);
		}
	}
	return out;
}

void OnHosts(ChiakiDiscoveryHost *hosts, size_t count, void *)
{
	auto str = [](const char *s) { return s ? std::string(s) : std::string(); };
	Writer w(Msg::Hosts);
	w.u32(static_cast<uint32_t>(count));
	for(size_t i = 0; i < count; ++i)
	{
		ChiakiDiscoveryHost &h = hosts[i];
		w.u8(h.state == CHIAKI_DISCOVERY_HOST_STATE_READY ? 1 : h.state == CHIAKI_DISCOVERY_HOST_STATE_STANDBY ? 2 : 0);
		w.str(str(h.host_name)).str(str(h.host_addr)).str(str(h.host_id)).str(str(h.system_version)).str(str(h.running_app_name));
		w.u8(chiaki_discovery_host_is_ps5(&h) ? 1 : 0);
		w.u32(static_cast<uint32_t>(chiaki_discovery_host_system_version_target(&h)));
	}
	Send(w);
}

// The text that says what a search goes to; equal texts = nothing to rebuild.
std::string DescribeSubnets(const std::vector<Subnet> &subnets)
{
	std::string s;
	for(const Subnet &n : subnets)
		s += (s.empty() ? "" : ", ") + Ipv4Text(n.broadcast) + " ('" + n.adapter + "')";
	return s;
}

void DiscoveryStopLocked()
{
	if(!gDiscoveryRunning)
		return;
	chiaki_discovery_service_fini(&gDiscovery);
	gDiscoveryRunning = false;
}

void DiscoveryStartLocked(const char *why)
{
	if(gDiscoveryRunning)
		return;
	const bool sandbox = NetSandbox();
	std::vector<std::string> leftOut;
	const std::vector<Subnet> subnets = sandbox ? std::vector<Subnet>{} : LocalSubnets(&leftOut);
	gDiscoverySubnets = DescribeSubnets(subnets);

	sockaddr_storage sendAddr{};
	auto *sin = reinterpret_cast<sockaddr_in *>(&sendAddr);
	sin->sin_family = AF_INET;
	sin->sin_addr.s_addr = sandbox ? htonl(INADDR_LOOPBACK) : INADDR_BROADCAST;
	// The search goes to 255.255.255.255 (which Windows sends out of one adapter only), to each subnet's own
	// broadcast address, and straight to the consoles' last addresses (some routers pass no broadcasts).
	std::vector<sockaddr_storage> extra;
	auto add = [&](in_addr a) {
		sockaddr_storage ss{};
		auto *s = reinterpret_cast<sockaddr_in *>(&ss);
		s->sin_family = AF_INET;
		s->sin_addr = a;
		extra.push_back(ss);
	};
	for(const Subnet &n : subnets)
		add(n.broadcast);
	std::string direct;
	for(const std::string &a : gDiscoveryExtra)
	{
		in_addr x{};
		if(!ParseIpv4(a, x) || (sandbox && !IsLoopback(a)) || (!sandbox && IsLoopback(a)))
			continue;
		add(x);
		direct += (direct.empty() ? "" : ", ") + a;
	}

	ChiakiDiscoveryServiceOptions opts{};
	opts.ping_ms = 500;
	opts.hosts_max = 16;
	opts.host_drop_pings = 3;
	opts.send_addr = &sendAddr;
	opts.send_addr_size = sizeof(sockaddr_in);
	opts.broadcast_addrs = extra.empty() ? nullptr : extra.data();
	opts.broadcast_num = extra.size();
	opts.cb = &OnHosts;
	opts.cb_user = nullptr;
	const ChiakiErrorCode err = chiaki_discovery_service_init(&gDiscovery, &opts, &gLog);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		Log(kError, "Discovery failed to start: %s", chiaki_error_string(err));
		return;
	}
	gDiscoveryRunning = true;
	std::string left;
	for(const std::string &l : leftOut)
		left += (left.empty() ? "" : ", ") + l;
	Log(kInfo, "Discovery running on %zu subnet(s)%s%s%s%s%s%s%s", subnets.size(), subnets.empty() ? "" : ": ", gDiscoverySubnets.c_str(),
	    direct.empty() ? "" : "; also searched directly: ", direct.c_str(), left.empty() ? "" : "; not searched: ", left.c_str(),
	    sandbox ? " (sandbox: this PC only)" : why);
}

// Watches Windows for address changes (a laptop joining Wi-Fi after the start, a new network, a VPN
// switching on) and builds the search again when the local networks are not the same any more.
HANDLE gNetChanged = nullptr;

void CALLBACK OnAddressChange(PVOID, PMIB_UNICASTIPADDRESS_ROW, MIB_NOTIFICATION_TYPE)
{
	if(gNetChanged)
		SetEvent(gNetChanged);
}

void StartNetworkWatch()
{
	static bool started = false;
	if(started)
		return;
	started = true;
	gNetChanged = CreateEventW(nullptr, FALSE, FALSE, nullptr);
	HANDLE notify = nullptr;
	if(!gNetChanged || NotifyUnicastIpAddressChange(AF_INET, &OnAddressChange, nullptr, FALSE, &notify) != NO_ERROR)
	{
		Log(kWarning, "Discovery: network changes cannot be watched; the search keeps the networks it started with");
		return;
	}
	std::thread([] {
		SetThreadDescription(GetCurrentThread(), L"Network watch");
		for(;;)
		{
			WaitForSingleObject(gNetChanged, INFINITE);
			// A change comes in bursts (address removed, added, the route): wait until it settles.
			while(WaitForSingleObject(gNetChanged, 2000) == WAIT_OBJECT_0)
			{
			}
			std::lock_guard lock(gDiscoveryMutex);
			if(!gDiscoveryRunning || NetSandbox())
				continue;
			const std::string now = DescribeSubnets(LocalSubnets());
			if(now == gDiscoverySubnets)
				continue;
			Log(kInfo, "Discovery: the network changed (was: %s)", gDiscoverySubnets.empty() ? "none" : gDiscoverySubnets.c_str());
			DiscoveryStopLocked();
			DiscoveryStartLocked("; rebuilt after a network change");
		}
	}).detach();
}

void DiscoveryStart(Reader &r)
{
	// Protocol 5: addresses to search directly as well.
	std::vector<std::string> extra;
	if(r.left() >= 4)
	{
		const uint32_t count = std::min<uint32_t>(r.u32(), 16);
		for(uint32_t i = 0; i < count && r.ok(); ++i)
			if(std::string a = r.str(); r.ok() && !a.empty() && a.size() < 64)
				extra.push_back(std::move(a));
	}
	std::lock_guard lock(gDiscoveryMutex);
	if(gDiscoveryRunning && extra == gDiscoveryExtra)
		return;
	gDiscoveryExtra = std::move(extra);
	DiscoveryStopLocked();
	DiscoveryStartLocked("");
	StartNetworkWatch();
}

void DiscoveryStop()
{
	std::lock_guard lock(gDiscoveryMutex);
	DiscoveryStopLocked();
}

// ---- Waking a console ----------------------------------------------------------------------------

// One row of Windows' neighbour (ARP) table.
struct Neighbour {
	std::string address;
	uint8_t mac[6] = {};
	bool reachable = false; // answered recently (NlnsReachable); otherwise stale, probed, ...
};

std::vector<Neighbour> NeighbourTable()
{
	std::vector<Neighbour> out;
	PMIB_IPNET_TABLE2 table = nullptr;
	if(GetIpNetTable2(AF_INET, &table) != NO_ERROR || !table)
		return out;
	for(ULONG i = 0; i < table->NumEntries; ++i)
	{
		const MIB_IPNET_ROW2 &row = table->Table[i];
		if(row.PhysicalAddressLength != 6 || row.State == NlnsUnreachable || row.State == NlnsIncomplete)
			continue;
		Neighbour n;
		n.address = Ipv4Text(row.Address.Ipv4.sin_addr);
		std::memcpy(n.mac, row.PhysicalAddress, 6);
		n.reachable = row.State == NlnsReachable || row.State == NlnsPermanent;
		out.push_back(n);
	}
	FreeMibTable(table);
	return out;
}

// The console's current address from the neighbour table ("" = not there). A reachable row wins.
std::string PickNeighbour(const std::vector<Neighbour> &table, const uint8_t mac[6])
{
	static const uint8_t none[6] = {};
	if(std::memcmp(mac, none, 6) == 0)
		return {};
	std::string found;
	for(const Neighbour &n : table)
		if(std::memcmp(n.mac, mac, 6) == 0)
		{
			if(n.reachable)
				return n.address;
			if(found.empty())
				found = n.address;
		}
	return found;
}

struct WakeTarget {
	std::string address;
	std::string why; // "neighbour table", "saved address", "broadcast, 'Wi-Fi'"
	bool broadcast = false;
};

// Where a wake packet goes: the address the neighbour table has for the console (its address now, if
// it was seen lately), the address the client names (where it was last seen), and every local subnet's
// broadcast address (a console that got a new address while resting, or one never seen on this network).
// An IPv6 address is left out: consoles are woken over IPv4. With `sandbox` only this PC's own addresses.
std::vector<WakeTarget> ChooseWakeTargets(const std::string &given, const std::string &neighbour, const std::vector<Subnet> &subnets, bool sandbox)
{
	std::vector<WakeTarget> out;
	auto allowed = [&](const std::string &a) { return !a.empty() && a.find(':') == std::string::npos && (!sandbox || IsLoopback(a)); };
	if(allowed(neighbour))
		out.push_back({neighbour, "neighbour table", false});
	if(allowed(given) && given != neighbour)
		out.push_back({given, "saved address", false});
	if(sandbox)
		return out;
	for(const Subnet &n : subnets)
		out.push_back({Ipv4Text(n.broadcast), "broadcast, '" + n.adapter + "'", true});
	if(subnets.empty() && out.empty())
		out.push_back({"255.255.255.255", "broadcast", true});
	return out;
}

void SendWakeResult(bool ok, const char *code, const std::string &neighbour, uint32_t unicast, uint32_t broadcast, const std::string &detail)
{
	Writer w(Msg::WakeResult);
	w.u8(ok ? 1 : 0).str(code).str(neighbour).u32(unicast).u32(broadcast).str(detail);
	Send(w);
}

std::string MacText(const uint8_t mac[6])
{
	char s[18] = {};
	std::snprintf(s, sizeof(s), "%02x:%02x:%02x:%02x:%02x:%02x", mac[0], mac[1], mac[2], mac[3], mac[4], mac[5]);
	return s;
}

void Wake(Reader &r)
{
	const std::string address = r.str();
	char hex[17] = {};
	r.raw(hex, 16);
	const bool ps5 = r.u8() != 0;
	if(!r.ok())
		return;
	uint8_t mac[6] = {};
	const bool haveMac = r.left() >= 6; // protocol 5
	if(haveMac)
		r.raw(mac, 6);
	// The registration key is ASCII hex (\0 padded); the wake credential is its numeric value.
	const size_t keyLength = strnlen(hex, 16);
	if(keyLength == 0 || keyLength > 8 || std::strspn(hex, "0123456789abcdefABCDEF") != keyLength)
	{
		Log(kError, "Wake: unexpected registration key format (invalid key length %zu): link the console again", keyLength);
		SendWakeResult(false, nxe::WakeCode::kBadKey, {}, 0, 0, {});
		return;
	}
	const uint64_t credential = std::strtoull(hex, nullptr, 16);
	const bool sandbox = NetSandbox();
	const std::string neighbour = haveMac ? PickNeighbour(NeighbourTable(), mac) : std::string();
	const std::vector<WakeTarget> targets = ChooseWakeTargets(address, neighbour, sandbox ? std::vector<Subnet>{} : LocalSubnets(), sandbox);
	if(targets.empty())
	{
		Log(kWarning, "Wake: console %s: no address known and no local network to send to", haveMac ? MacText(mac).c_str() : "(no MAC)");
		SendWakeResult(false, nxe::WakeCode::kNoTarget, neighbour, 0, 0, {});
		return;
	}
	uint32_t unicast = 0, broadcast = 0;
	std::string sent, failed;
	const unsigned port = ps5 ? 9302 : 987;
	// One socket for every wake packet, bound once. Without it libchiaki makes a new socket per packet,
	// and while the search holds port 9304 each of them logged "failed to bind port ..." (twice a second
	// while a console wakes up). Wake runs on the command thread only.
	static ChiakiDiscovery wakeSocket{};
	static bool wakeSocketReady = false;
	if(!wakeSocketReady)
		wakeSocketReady = chiaki_discovery_init(&wakeSocket, &gLog, AF_INET) == CHIAKI_ERR_SUCCESS;
	for(const WakeTarget &t : targets)
	{
		const ChiakiErrorCode err = chiaki_discovery_wakeup(&gLog, wakeSocketReady ? &wakeSocket : nullptr, t.address.c_str(), credential, ps5);
		const std::string item = t.address + ":" + std::to_string(port) + " (" + t.why + ")";
		if(err == CHIAKI_ERR_SUCCESS)
		{
			(t.broadcast ? broadcast : unicast)++;
			sent += (sent.empty() ? "" : ", ") + item;
		}
		else
			failed += (failed.empty() ? "" : ", ") + item + ": " + chiaki_error_string(err);
	}
	const std::string detail = "sent to " + (sent.empty() ? std::string("nothing") : sent) + (failed.empty() ? "" : "; failed: " + failed);
	// A client sends Wake again every second while it waits: the same line once a minute is enough.
	static std::string lastLine;
	static uint64_t lastLineMs = 0;
	const std::string line = MacText(mac) + address + neighbour + detail;
	const bool repeat = line == lastLine && GetTickCount64() - lastLineMs < 60000;
	if(!repeat)
	{
		lastLine = line;
		lastLineMs = GetTickCount64();
	}
	if(!repeat || unicast + broadcast == 0)
		Log(unicast + broadcast ? kInfo : kError, "Wake: console %s, credential from registration key (%zu hex chars) ok; neighbour table says %s (saved %s); %s",
	    haveMac ? MacText(mac).c_str() : "(no MAC)", keyLength, neighbour.empty() ? "nothing" : neighbour.c_str(), address.empty() ? "none" : address.c_str(),
	    detail.c_str());
	if(unicast + broadcast == 0)
		SendWakeResult(false, nxe::WakeCode::kSendFailed, neighbour, 0, 0, detail);
	else
		SendWakeResult(true, nxe::WakeCode::kOk, neighbour, unicast, broadcast, detail);
}

// ------------------------------------------------------------------------------------------------
// Linking with a console (the 8-digit code)

ChiakiRegist gRegist{};
bool gRegistStarted = false;

void RegistReset()
{
	if(!gRegistStarted)
		return;
	chiaki_regist_stop(&gRegist); // joins its thread: never from inside OnRegistEvent
	chiaki_regist_fini(&gRegist);
	gRegistStarted = false;
}

// A failed link: the engine's sentence (older clients show it as it is), and since protocol 5 the code,
// the console's RP-Application-Reason and its HTTP answer, for the client's own words.
void SendRegistFailure(const char *error, const char *code = nxe::RegistCode::kBadRequest, uint32_t reason = 0, uint32_t http = 0)
{
	char extra[128] = {};
	if(http)
		std::snprintf(extra, sizeof(extra), ", HTTP %u", http);
	if(reason)
		std::snprintf(extra + std::strlen(extra), sizeof(extra) - std::strlen(extra), ", RP-Application-Reason %#x (%s)", reason,
		              chiaki_rp_application_reason_string(reason));
	Log(kWarning, "Link failed: %s (code %s%s)", error, code, extra);
	Writer w(Msg::RegistResult);
	w.u8(0).str(error).str(code).u32(reason).u32(http);
	Send(w);
}

// libchiaki's step a link failed at (see regist.c in CMakeLists.txt) as the protocol's code.
const char *RegistCodeForStage(int stage)
{
	switch(stage)
	{
		case 1: return nxe::RegistCode::kNoAnswer;
		case 2: return nxe::RegistCode::kSearchFailed;
		case 3: return nxe::RegistCode::kConnectFailed;
		case 4: return nxe::RegistCode::kNoResponse;
		case 5: return nxe::RegistCode::kRefused;
		case 6:
		case 7: return nxe::RegistCode::kPsnConnection;
		default: return nxe::RegistCode::kBadResponse;
	}
}

const char *RegistTextForStage(int stage)
{
	switch(stage)
	{
		case 1: return "the console did not answer the search (keep the code on its screen; both devices must be on the same network)";
		case 2: return "the search could not be sent (no network?)";
		case 3: return "the console answered but took no connection for the request";
		case 4: return "the console did not answer the request";
		case 5: return "the console refused the link";
		case 6:
		case 7: return "the connection to the console broke during the exchange";
		default: return "the console's answer could not be read";
	}
}

void OnRegistEvent(ChiakiRegistEvent *event, void *)
{
	switch(event->type)
	{
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_SUCCESS: {
			const ChiakiRegisteredHost &h = *event->registered_host;
			Writer w(Msg::RegistResult);
			w.u8(1).str("").str(h.server_nickname).raw(h.server_mac, 6).u32(static_cast<uint32_t>(h.target));
			w.raw(h.rp_regist_key, 16).raw(h.rp_key, 16).u32(h.rp_key_type).u32(h.console_pin);
			Send(w);
			break;
		}
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_FAILED:
			SendRegistFailure(RegistTextForStage(nxe_regist_stage), RegistCodeForStage(nxe_regist_stage), nxe_regist_reason, nxe_regist_http);
			break;
		case CHIAKI_REGIST_EVENT_TYPE_FINISHED_CANCELED: SendRegistFailure("registration cancelled", nxe::RegistCode::kCancelled); break;
	}
}

void RegistStart(Reader &r)
{
	RegistReset();
	const std::string address = r.str();
	ChiakiRegistInfo info{};
	info.target = static_cast<ChiakiTarget>(r.u32());
	r.raw(info.psn_account_id, sizeof(info.psn_account_id));
	info.pin = r.u32();
	info.console_pin = r.u32();
	if(!r.ok())
		return SendRegistFailure("bad request");
	if(NetSandbox() && address != "255.255.255.255" && !IsLoopback(address))
		return SendRegistFailure("sandbox: only addresses on this PC", nxe::RegistCode::kSearchFailed);
	if(address == "255.255.255.255" && NetSandbox())
		return SendRegistFailure("sandbox: no broadcast", nxe::RegistCode::kSearchFailed);
	Log(kInfo, "Link: search to %s:9295 (%s)", address.c_str(), info.target >= CHIAKI_TARGET_PS5_UNKNOWN ? "PS5" : "PS4");
	info.host = address.c_str(); // copied by chiaki_regist_start
	info.broadcast = address == "255.255.255.255";
	info.psn_online_id = nullptr;
	const ChiakiErrorCode err = chiaki_regist_start(&gRegist, &gLog, &info, &OnRegistEvent, nullptr);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		SendRegistFailure((std::string("could not start registration: ") + chiaki_error_string(err)).c_str());
		return;
	}
	gRegistStarted = true;
}

// ------------------------------------------------------------------------------------------------
// PSN: the consoles on an account (for internet play)

void ListDevices(uint32_t requestId, std::string token)
{
	// A web request: off the command thread.
	std::thread([requestId, token = std::move(token)] {
		std::string error;
		uint32_t total = 0;
		std::vector<uint8_t> body;
		for(const auto type : {CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5, CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4})
		{
			ChiakiHolepunchDeviceInfo *devices = nullptr;
			size_t count = 0;
			const ChiakiErrorCode err = chiaki_holepunch_list_devices(token.c_str(), type, &devices, &count, &gLog);
			if(err != CHIAKI_ERR_SUCCESS)
			{
				// (Only the PS5 request can say something went wrong: PSN has no such list for PS4 consoles, so that
				// request always fails. Its failure once hid "no PS5 on this account" behind "device list failed".)
				if(error.empty() && type == CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5)
					error = std::string("PSN device list failed: ") + chiaki_error_string(err);
				continue;
			}
			for(size_t i = 0; i < count; ++i)
			{
				const std::string name(devices[i].device_name, strnlen(devices[i].device_name, sizeof(devices[i].device_name)));
				const uint32_t len = static_cast<uint32_t>(name.size());
				const auto *lp = reinterpret_cast<const uint8_t *>(&len);
				body.insert(body.end(), lp, lp + 4);
				body.insert(body.end(), name.begin(), name.end());
				body.insert(body.end(), devices[i].device_uid, devices[i].device_uid + 32);
				body.push_back(devices[i].type == CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 ? 1 : 0);
				body.push_back(devices[i].remoteplay_enabled ? 1 : 0);
				++total;
			}
			chiaki_holepunch_free_device_list(&devices);
		}
		Writer w(Msg::DevicesResult);
		w.u32(requestId).str(total ? std::string() : error).u32(total).raw(body.data(), body.size());
		Send(w);
	}).detach();
}

void NewDeviceUid(uint32_t requestId)
{
	char duid[CHIAKI_DUID_STR_SIZE] = {};
	size_t size = sizeof(duid);
	chiaki_holepunch_generate_client_device_uid(duid, &size);
	Writer w(Msg::DeviceUid);
	w.u32(requestId).str(duid);
	Send(w);
}

// ------------------------------------------------------------------------------------------------
// Packet priority (SessionParams.priority)
//
// What this PC sends to the console during a stream (controller input, the loss reports, the
// microphone) is marked as time-critical traffic. On Wi-Fi the PC's own radio then sends it ahead of
// ordinary traffic (WMM "video" class), and a router that honours the mark does the same. The picture
// travels the other way and is marked, or not, by the console: nothing here changes that. On a cable
// there is no queue to jump, so there is nothing to gain.
//
// Windows ignores a plain IP_TOS on a socket; the mark has to be asked for through qWAVE. It is loaded
// when first wanted: Windows editions without it (some server and stripped-down ones) run the engine
// exactly as before, and the stream goes on unmarked.

struct Qwave {
	HMODULE dll = nullptr;
	BOOL(WINAPI *create)(PQOS_VERSION, PHANDLE) = nullptr;
	BOOL(WINAPI *close)(HANDLE) = nullptr;
	BOOL(WINAPI *add)(HANDLE, SOCKET, PSOCKADDR, QOS_TRAFFIC_TYPE, DWORD, PQOS_FLOWID) = nullptr;
	bool ok = false;
};

const Qwave &GetQwave()
{
	static const Qwave q = [] {
		Qwave w;
		w.dll = LoadLibraryExW(L"qwave.dll", nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
		if(!w.dll)
			return w;
		w.create = reinterpret_cast<decltype(w.create)>(reinterpret_cast<void *>(GetProcAddress(w.dll, "QOSCreateHandle")));
		w.close = reinterpret_cast<decltype(w.close)>(reinterpret_cast<void *>(GetProcAddress(w.dll, "QOSCloseHandle")));
		w.add = reinterpret_cast<decltype(w.add)>(reinterpret_cast<void *>(GetProcAddress(w.dll, "QOSAddSocketToFlow")));
		w.ok = w.create && w.close && w.add;
		return w;
	}();
	return q;
}

// The class asked for. "Audio/video" (DSCP 40, WMM video class) by default: ahead of ordinary traffic,
// and the radio may still bundle packets, which matters with a controller that reports 1000 times a
// second. NXE_QOS_TYPE=voice asks for the "voice" class instead (DSCP 56), for experiments.
QOS_TRAFFIC_TYPE PriorityClass(const char **name, int *dscp)
{
	char v[16] = {};
	const bool voice = GetEnvironmentVariableA("NXE_QOS_TYPE", v, sizeof(v)) > 0 && _stricmp(v, "voice") == 0;
	*name = voice ? "voice" : "audio/video";
	*dscp = voice ? 56 : 40;
	return voice ? QOSTrafficTypeVoice : QOSTrafficTypeAudioVideo;
}

// Marks a connected socket. Returns the handle to close when the socket is done with (nullptr = not
// marked; `error` then says why).
HANDLE MarkSocket(SOCKET sock, std::string &error)
{
	const Qwave &q = GetQwave();
	if(!q.ok)
	{
		error = "this Windows has no qWAVE (qwave.dll)";
		return nullptr;
	}
	QOS_VERSION version{1, 0};
	HANDLE handle = nullptr;
	if(!q.create(&version, &handle))
	{
		error = "QOSCreateHandle failed (error " + std::to_string(GetLastError()) + ")";
		return nullptr;
	}
	const char *name = nullptr;
	int dscp = 0;
	const QOS_TRAFFIC_TYPE type = PriorityClass(&name, &dscp);
	QOS_FLOWID flow = 0;
	// The socket is connected, so no destination is named. Non-adaptive: the mark is set at once,
	// without qWAVE first probing whether the network takes it.
	if(!q.add(handle, sock, nullptr, type, QOS_NON_ADAPTIVE_FLOW, &flow))
	{
		error = "QOSAddSocketToFlow failed (error " + std::to_string(GetLastError()) + ")";
		q.close(handle);
		return nullptr;
	}
	error = std::string("class ") + name + ", DSCP " + std::to_string(dscp);
	return handle;
}

void UnmarkSocket(HANDLE handle)
{
	if(handle)
		GetQwave().close(handle);
}

// Developer check ("nixani-engine.exe --qostest <address>"): marks a UDP socket the way a stream's is
// marked and sends two seconds of small packets to the discard port of that address, so the mark can
// be looked at with a packet capture (for example "pktmon start --capture --pkt-size 64" as
// administrator, or Wireshark with the filter "udp.port == 9": the IP header's DSCP field).
int QosTest(const char *address)
{
	WSADATA wsa{};
	WSAStartup(MAKEWORD(2, 2), &wsa);
	sockaddr_in to{};
	to.sin_family = AF_INET;
	to.sin_port = htons(9);
	if(inet_pton(AF_INET, address, &to.sin_addr) != 1)
	{
		std::printf("qostest: \"%s\" is not an IPv4 address\n", address);
		return 2;
	}
	const SOCKET sock = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
	if(sock == INVALID_SOCKET || connect(sock, reinterpret_cast<const sockaddr *>(&to), sizeof(to)) != 0)
	{
		std::printf("qostest: could not open a socket to %s (error %d)\n", address, WSAGetLastError());
		return 2;
	}
	std::string info;
	const HANDLE handle = MarkSocket(sock, info);
	std::printf("qostest: %s: %s\n", handle ? "socket marked" : "NOT marked", info.c_str());
	int sent = 0;
	for(int i = 0; i < 200; ++i)
	{
		const char payload[32] = "nixani-engine qostest";
		if(send(sock, payload, sizeof(payload), 0) == sizeof(payload))
			++sent;
		Sleep(10);
	}
	std::printf("qostest: %d of 200 packets sent to %s port 9\n", sent, address);
	UnmarkSocket(handle);
	closesocket(sock);
	return handle ? 0 : 1;
}

// ------------------------------------------------------------------------------------------------
// The Remote Play session

// RegistPsn runs as a session that ends once the console has handed over its keys: what such a
// session reports goes out as registration messages instead of session ones.
std::atomic<bool> gPsnRegist{false}, gPsnRegistDone{false};

// The protocol's code for how a session ended (SessionState.code, protocol 5).
std::string SessionCodeFor(ChiakiQuitReason reason)
{
	switch(reason)
	{
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE: return nxe::SessionCode::kInUse;
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_CONNECTION_REFUSED: return nxe::SessionCode::kRefused;
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_CRASH: return nxe::SessionCode::kCrash;
		case CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_VERSION_MISMATCH: return nxe::SessionCode::kVersion;
		case CHIAKI_QUIT_REASON_PSN_REGIST_FAILED: {
			if(nxe_psn_regist_timed_out)
				return nxe::SessionCode::kPsnTimeout;
			std::string code = nxe::SessionCode::kPsnRegist;
			if(nxe_regist_reason)
			{
				char hex[16];
				std::snprintf(hex, sizeof(hex), ":%x", nxe_regist_reason);
				code += hex;
			}
			return code;
		}
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_UNKNOWN:
		case CHIAKI_QUIT_REASON_STREAM_CONNECTION_REMOTE_DISCONNECTED: return nxe::SessionCode::kDisconnected;
		case CHIAKI_QUIT_REASON_CTRL_UNKNOWN:
		case CHIAKI_QUIT_REASON_CTRL_CONNECT_FAILED:
		case CHIAKI_QUIT_REASON_CTRL_CONNECTION_REFUSED: return nxe::SessionCode::kCtrl;
		default: return {};
	}
}

// One word for a libchiaki error, for the "internet:<step>:<error>" codes.
const char *ErrorWord(ChiakiErrorCode err)
{
	switch(err)
	{
		case CHIAKI_ERR_TIMEOUT: return "timeout";
		case CHIAKI_ERR_HTTP_NONOK: return "http";
		case CHIAKI_ERR_HOST_DOWN:
		case CHIAKI_ERR_HOST_UNREACH: return "unreachable";
		case CHIAKI_ERR_CONNECTION_REFUSED: return "refused";
		case CHIAKI_ERR_CANCELED: return "canceled";
		case CHIAKI_ERR_NETWORK:
		case CHIAKI_ERR_DISCONNECTED: return "network";
		default: return "other";
	}
}

// A session's PSN link ended without the keys: the RegistResult code for it.
std::string RegistCodeForPsnEnd(const std::string &sessionCode)
{
	if(sessionCode.rfind(nxe::SessionCode::kInternet, 0) == 0)
		return sessionCode; // not reached through PSN: the internet step says where it stopped
	if(sessionCode == nxe::SessionCode::kPsnTimeout)
		return nxe::RegistCode::kPsnTimeout;
	if(nxe_regist_stage == 5)
		return nxe::RegistCode::kRefused;
	return nxe::RegistCode::kPsnConnection;
}

void SendState(nxe::SessionPhase phase, bool isError, const std::string &text, const std::string &code = {})
{
	if(gPsnRegist.load())
	{
		if(phase == nxe::SessionPhase::Connecting && !text.empty())
		{
			Writer w(Msg::RegistProgress);
			w.str(text == "Starting the stream..." ? "Asking the console for its keys..." : text);
			Send(w);
		}
		else if(phase == nxe::SessionPhase::Ended && !gPsnRegistDone.exchange(true))
		{
			// The same steps as internet play fail with its wording: say what it means for linking.
			static const std::string internet = "internet connection failed";
			std::string why = text.empty() ? "the console did not answer" : text;
			if(why.rfind(internet, 0) == 0)
				why = "the console could not be reached through PlayStation Network" + why.substr(internet.size()) +
				      ". It has to be on (or in rest mode with its internet connection kept), signed in to this account, with Remote Play enabled";
			else if(code == nxe::SessionCode::kPsnTimeout)
				why = "the console was reached through PlayStation Network but did not hand over its keys in time";
			SendRegistFailure(why.c_str(), RegistCodeForPsnEnd(code).c_str(), nxe_regist_stage == 5 ? nxe_regist_reason : 0,
			                  nxe_regist_stage == 5 ? nxe_regist_http : 0);
		}
		return;
	}
	Writer w(Msg::SessionState);
	w.u8(static_cast<uint8_t>(phase)).u8(isError ? 1 : 0).str(text).str(code);
	Send(w);
}

constexpr unsigned kMicRate = 48000, kMicFrame = 480; // what the console takes: 48 kHz, 10 ms at a time

struct Session {
	ChiakiSession session{};
	ChiakiOpusDecoder opus{};
	bool init = false, started = false, opusInit = false;
	// The player's microphone, when the client sends one: encoded here and sent to the console.
	ChiakiOpusEncoder mic{};
	bool micInit = false, micConnected = false, micLive = false;
	std::atomic<bool> streaming{false};

	// Internet play: the PSN handshake runs on its own thread, then starts the session.
	ChiakiHolepunchSession holepunch = nullptr;
	std::thread psnThread;
	std::atomic<bool> psnCancel{false};
	uint8_t deviceUid[32] = {};

	ChiakiOrientationTracker orient{};
	ChiakiAccelNewZero accelZero{};
	int hapticLevel = 3, triggerLevel = 3;
	uint32_t audioChannels = 2;
	std::atomic<uint64_t> fecFailures{0}, keyframeRequests{0};

	// Protocol 4: the console's on-screen keyboard is open (between its "open" and "close"), and the
	// packet priority mark on the stream's socket.
	std::atomic<bool> keyboardOpen{false};
	bool priority = false;
	HANDLE qos = nullptr;

	std::thread statsThread;
	std::atomic<bool> statsStop{false};
};
std::unique_ptr<Session> gSession;

bool OnVideoSample(uint8_t *buf, size_t size, int32_t framesLost, bool recovered, void *)
{
	const int64_t received = Qpc();
	BoostCurrentThread();
	Writer w(Msg::Video);
	w.u64(static_cast<uint64_t>(received)).i32(framesLost).u8(recovered ? 1 : 0).raw(buf, size);
	Send(w);
	return true; // a client that cannot decode a frame asks for a keyframe
}

void OnAudioSettings(uint32_t channels, uint32_t rate, void *user)
{
	static_cast<Session *>(user)->audioChannels = channels;
	Writer w(Msg::AudioFormat);
	w.u32(channels).u32(rate);
	Send(w);
}

void OnAudioFrame(int16_t *buf, size_t samples, void *user)
{
	BoostCurrentThread();
	Writer w(Msg::Audio);
	w.raw(buf, samples * static_cast<Session *>(user)->audioChannels * sizeof(int16_t)); // `samples` counts per channel
	Send(w);
}

void OnHapticsFrame(uint8_t *buf, size_t size, void *)
{
	if(!buf || !size)
		return;
	Writer w(Msg::Haptics);
	w.raw(buf, size);
	Send(w);
}

void OnCantDisplay(void *, bool cantDisplay)
{
	Writer w(Msg::CantDisplay);
	w.u8(cantDisplay ? 1 : 0);
	Send(w);
}

void OnEvent(ChiakiEvent *event, void *user)
{
	auto *self = static_cast<Session *>(user);
	switch(event->type)
	{
		case CHIAKI_EVENT_CONNECTED:
			self->streaming = true;
			if(self->priority && !self->qos)
			{
				std::string info;
				self->qos = MarkSocket(self->session.stream_connection.takion.sock, info);
				if(self->qos)
					Log(kInfo, "Packet priority: what this PC sends to the console is marked (%s)", info.c_str());
				else
					Log(kWarning, "Packet priority: not marked, the stream runs as usual (%s)", info.c_str());
			}
			SendState(nxe::SessionPhase::Streaming, false, {});
			break;
		// The console's on-screen keyboard (only reported when the session was started with keyboard = 1).
		case CHIAKI_EVENT_KEYBOARD_OPEN:
		case CHIAKI_EVENT_KEYBOARD_TEXT_CHANGE: {
			const bool open = event->type == CHIAKI_EVENT_KEYBOARD_OPEN;
			if(open)
				self->keyboardOpen = true;
			Writer w(open ? Msg::KeyboardOpen : Msg::KeyboardTextChanged);
			w.str(event->keyboard.text_str ? event->keyboard.text_str : "");
			Send(w);
			break;
		}
		case CHIAKI_EVENT_KEYBOARD_REMOTE_CLOSE:
			self->keyboardOpen = false;
			Send(Msg::KeyboardClosed);
			break;
		case CHIAKI_EVENT_REGIST:
			if(gPsnRegist.load() && !gPsnRegistDone.exchange(true))
			{
				const ChiakiRegisteredHost &h = event->host;
				Writer w(Msg::RegistResult);
				w.u8(1).str("").str(h.server_nickname).raw(h.server_mac, 6).u32(static_cast<uint32_t>(h.target));
				w.raw(h.rp_regist_key, 16).raw(h.rp_key, 16).u32(h.rp_key_type).u32(h.console_pin);
				Send(w);
			}
			break;
		case CHIAKI_EVENT_LOGIN_PIN_REQUEST: {
			Writer w(Msg::LoginPinRequest);
			w.u8(event->login_pin_request.pin_incorrect ? 1 : 0);
			Send(w);
			break;
		}
		case CHIAKI_EVENT_NICKNAME_RECEIVED: {
			Writer w(Msg::Nickname);
			w.str(event->server_nickname);
			Send(w);
			break;
		}
		case CHIAKI_EVENT_RUMBLE: {
			Writer w(Msg::Rumble);
			w.u8(event->rumble.left).u8(event->rumble.right);
			Send(w);
			break;
		}
		case CHIAKI_EVENT_TRIGGER_EFFECTS: {
			Writer w(Msg::TriggerEffects);
			w.u8(event->trigger_effects.type_left).u8(event->trigger_effects.type_right);
			w.raw(event->trigger_effects.left, 10).raw(event->trigger_effects.right, 10);
			Send(w);
			break;
		}
		case CHIAKI_EVENT_HAPTIC_INTENSITY:
		case CHIAKI_EVENT_TRIGGER_INTENSITY: {
			// libchiaki: Off 0, Strong 1, Medium 2, Weak 3 -> protocol: 0 off .. 3 strong.
			const int level = event->intensity == Off ? 0 : event->intensity == Weak ? 1 : event->intensity == Medium ? 2 : 3;
			(event->type == CHIAKI_EVENT_HAPTIC_INTENSITY ? self->hapticLevel : self->triggerLevel) = level;
			Writer w(Msg::Intensity);
			w.u8(static_cast<uint8_t>(self->hapticLevel)).u8(static_cast<uint8_t>(self->triggerLevel));
			Send(w);
			break;
		}
		case CHIAKI_EVENT_VIDEO_FEC_FAILURE:
			self->fecFailures.fetch_add(1);
			if(!event->video_fec_failure.idr_request_sent)
			{
				chiaki_session_request_idr(&self->session);
				chiaki_video_receiver_set_waiting_for_idr(self->session.stream_connection.video_receiver, true);
			}
			self->keyframeRequests.fetch_add(1);
			break;
		case CHIAKI_EVENT_QUIT: {
			self->streaming = false;
			std::string reason = chiaki_quit_reason_string(event->quit.reason);
			if(event->quit.reason_str && *event->quit.reason_str)
				reason += std::string(": ") + event->quit.reason_str;
			if(event->quit.reason == CHIAKI_QUIT_REASON_PSN_REGIST_FAILED && nxe_psn_regist_timed_out)
				reason = "The console was reached through PSN but did not send its keys in time";
			std::string code = SessionCodeFor(event->quit.reason);
			if(code.empty() && gLoginRefused.load())
			{
				code = nxe::SessionCode::kLoginRefused;
				reason = "The console turned the session down when it started (its sign-in step)";
			}
			// How often a socket said "readable" with nothing to read (Windows), handled by waiting again.
			Log(kInfo, "Session ended: %s%s%s; spurious socket wakeups: %lu", reason.c_str(), code.empty() ? "" : ", code ", code.c_str(), nxe_spurious_wakeups);
			SendState(nxe::SessionPhase::Ended, chiaki_quit_reason_is_error(event->quit.reason), reason, code);
			break;
		}
		default: break;
	}
}

void RunPsnConnect(Session *s)
{
	SetThreadDescription(GetCurrentThread(), L"PSN connect");
	const ChiakiHolepunchConsoleType type = s->session.target >= CHIAKI_TARGET_PS5_UNKNOWN ? CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS5 : CHIAKI_HOLEPUNCH_CONSOLE_TYPE_PS4;
	auto fail = [&](const char *what, const char *id, ChiakiErrorCode err) {
		if(s->psnCancel.load())
			return;
		Log(kWarning, "Internet play: %s failed: %s", what, chiaki_error_string(err));
		SendState(nxe::SessionPhase::Ended, true, std::string("internet connection failed (") + what + ": " + chiaki_error_string(err) + ")",
		          std::string(nxe::SessionCode::kInternet) + ":" + id + ":" + ErrorWord(err));
	};
	auto step = [&](const char *stage, const char *what, const char *id, auto fn) {
		if(s->psnCancel.load())
			return false;
		SendState(nxe::SessionPhase::Connecting, false, stage);
		const uint64_t began = GetTickCount64();
		const ChiakiErrorCode err = fn();
		if(err != CHIAKI_ERR_SUCCESS)
		{
			fail(what, id, err);
			return false;
		}
		Log(kInfo, "Internet play: %s ok (%.1f s)", what, (GetTickCount64() - began) / 1000.0);
		return true;
	};
	// Same order as chiaki-ng: UPnP (optional port mapping), PSN session, offer, start, punch control hole.
	if(!step("Checking your router (UPnP)...", "UPnP discovery", "upnp", [&] { return chiaki_holepunch_upnp_discover(s->holepunch); }) ||
	   !step("Creating the PSN session...", "PSN session", "psn-session", [&] { return chiaki_holepunch_session_create(s->holepunch); }) ||
	   !step("Sending connection offer...", "offer", "offer", [&] { return holepunch_session_create_offer(s->holepunch); }) ||
	   !step("Waiting for the console to answer...", "console start", "console-start", [&] { return chiaki_holepunch_session_start(s->holepunch, s->deviceUid, type); }) ||
	   !step("Punching through the routers...", "control hole punch", "punch", [&] { return chiaki_holepunch_session_punch_hole(s->holepunch, CHIAKI_HOLEPUNCH_PORT_TYPE_CTRL); }))
		return;
	{
		int32_t increment = 0;
		bool random = false;
		if(chiaki_holepunch_session_get_stun_allocation(s->holepunch, &increment, &random))
			Log(kInfo, "Internet play: this side's router %s (STUN port step %d)",
			    random ? "changes ports at random (hard to punch through)"
			    : increment < 0 ? "was not tested"
			    : increment ? "rewrites ports in steps (port rewriting NAT detected)"
			                : "keeps ports as they are",
			    increment);
	}
	if(s->psnCancel.load())
		return;
	SendState(nxe::SessionPhase::Connecting, false, "Starting the stream...");
	const ChiakiErrorCode err = chiaki_session_start(&s->session);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		fail("session start", "session-start", err);
		return;
	}
	s->started = true;
}

void SessionStop(bool announce)
{
	if(!gSession)
	{
		if(announce)
			Send(Msg::SessionStopped);
		return;
	}
	Session *s = gSession.get();
	s->streaming = false;
	s->statsStop = true;
	if(s->statsThread.joinable())
		s->statsThread.join();
	if(s->psnThread.joinable())
	{
		s->psnCancel = true;
		// Only the connecting is told to stop. The thread that listens to PSN stays up: chiaki_holepunch_session_fini
		// needs it to take our session off PlayStation Network. (Stopping it here left every session there, the ones of
		// failed and cancelled tries too, and a console that still has the old one can refuse the next try.)
		if(s->holepunch)
			chiaki_holepunch_main_thread_cancel(s->holepunch, false);
		s->psnThread.join();
	}
	if(s->started)
	{
		chiaki_session_stop(&s->session);
		chiaki_session_join(&s->session);
	}
	if(s->init)
		chiaki_session_fini(&s->session); // also ends the PSN session (internet play)
	UnmarkSocket(s->qos);
	if(s->opusInit)
		chiaki_opus_decoder_fini(&s->opus);
	if(s->micInit)
		chiaki_opus_encoder_fini(&s->mic);
	gSession.reset();
	if(announce)
		Send(Msg::SessionStopped);
}

// autoRegist: the session only fetches the console's keys through PSN and ends (RegistPsn).
void StartSession(const nxe::SessionParams &p, bool autoRegist)
{
	gSession = std::make_unique<Session>();
	Session *s = gSession.get();
	std::memcpy(s->deviceUid, p.deviceUid, sizeof(s->deviceUid));
	// What a link inside this session (internet play, RegistPsn) reports starts from nothing.
	nxe_regist_stage = 0;
	nxe_regist_http = nxe_regist_reason = 0;
	nxe_psn_regist_timed_out = 0;
	nxe_spurious_wakeups = 0;
	gLoginRefused = false;
	chiaki_orientation_tracker_init(&s->orient);

	ChiakiConnectInfo ci{};
	ci.ps5 = p.ps5;
	ci.host = p.host.c_str();
	std::memcpy(ci.regist_key, p.registKey, sizeof(ci.regist_key));
	std::memcpy(ci.morning, p.rpKey, sizeof(ci.morning));
	std::memcpy(ci.psn_account_id, p.accountId, sizeof(ci.psn_account_id));
	const ChiakiVideoResolutionPreset res = p.resolution <= 360   ? CHIAKI_VIDEO_RESOLUTION_PRESET_360p
	                                        : p.resolution <= 540 ? CHIAKI_VIDEO_RESOLUTION_PRESET_540p
	                                        : p.resolution <= 720 ? CHIAKI_VIDEO_RESOLUTION_PRESET_720p
	                                                              : CHIAKI_VIDEO_RESOLUTION_PRESET_1080p;
	chiaki_connect_video_profile_preset(&ci.video_profile, res, p.fps <= 30 ? CHIAKI_VIDEO_FPS_PRESET_30 : CHIAKI_VIDEO_FPS_PRESET_60);
	if(p.bitrateKbps > 0)
		ci.video_profile.bitrate = std::min(p.bitrateKbps, nxe::kMaxBitrateKbps);
	// The minimum never asks for more than the bitrate itself. Linking through PSN asks for none.
	const uint32_t minBitrate = autoRegist ? 0 : std::min(p.minBitrateKbps, ci.video_profile.bitrate);
	nxe_min_bandwidth_kbps = minBitrate;
	nxe_console_target_bitrate = 0;
	const uint32_t lossPermille = std::min(p.lossReportPermille, nxe::kMaxLossReportPermille);
	s->priority = p.priority && !autoRegist;
	ci.video_profile.codec = p.codec == 2 ? CHIAKI_CODEC_H265_HDR : p.codec == 1 ? CHIAKI_CODEC_H265 : CHIAKI_CODEC_H264;
	ci.video_profile_auto_downgrade = true; // e.g. a base PS4 cannot do 1080p
	ci.enable_keyboard = p.keyboard && !autoRegist;
	ci.enable_dualsense = p.dualsense;
	ci.audio_video_disabled = CHIAKI_NONE_DISABLED;
	ci.auto_regist = autoRegist;
	// libchiaki tells the console five times a second how many packets arrived and how many were lost,
	// and never reports more loss than this share. The console answers reported loss by sending a lower
	// quality picture. 0 = "nothing was lost" is reported whatever happens (the client's "hold the bitrate").
	ci.packet_loss_max = lossPermille / 1000.0;
	ci.enable_idr_on_fec_failure = true; // ask for a recovery frame immediately instead of waiting

	auto fail = [&](const std::string &why) {
		gSession.reset();
		SendState(nxe::SessionPhase::Ended, true, why);
	};
	if(p.internet)
	{
		s->holepunch = chiaki_holepunch_session_init(p.psnToken.c_str(), &gLog);
		if(!s->holepunch)
			return fail("could not start a PSN session");
		ci.holepunch_session = s->holepunch;
	}
	ChiakiErrorCode err = chiaki_session_init(&s->session, &ci, &gLog);
	if(err != CHIAKI_ERR_SUCCESS)
	{
		if(s->holepunch)
			chiaki_holepunch_session_fini(s->holepunch);
		return fail(std::string("session init failed: ") + chiaki_error_string(err));
	}
	s->init = true;

	chiaki_opus_decoder_init(&s->opus, &gLog);
	s->opusInit = true;
	chiaki_opus_decoder_set_cb(&s->opus, &OnAudioSettings, &OnAudioFrame, s);
	ChiakiAudioSink sink{};
	chiaki_opus_decoder_get_sink(&s->opus, &sink);
	chiaki_session_set_audio_sink(&s->session, &sink);
	chiaki_session_set_video_sample_cb(&s->session, &OnVideoSample, s);
	// Ready for a microphone (48 kHz stereo, 10 ms frames). Nothing is sent unless the client opens it.
	chiaki_opus_encoder_init(&s->mic, &gLog);
	s->micInit = true;
	ChiakiAudioHeader micHeader{};
	chiaki_audio_header_set(&micHeader, 2, 16, kMicRate, kMicFrame);
	chiaki_opus_encoder_header(&micHeader, &s->mic, &s->session);
	ChiakiAudioSink haptics{};
	haptics.user = s;
	haptics.frame_cb = &OnHapticsFrame;
	chiaki_session_set_haptics_sink(&s->session, &haptics);
	chiaki_session_set_event_cb(&s->session, &OnEvent, s);
	// libchiaki calls this without a null check when the console shows content that can't be
	// streamed (YouTube, Netflix, ...), so it must always be set.
	ChiakiCtrlDisplaySink displaySink{};
	displaySink.user = s;
	displaySink.cantdisplay_cb = &OnCantDisplay;
	chiaki_session_ctrl_set_display_sink(&s->session, &displaySink);

	Log(kInfo, "Connecting to %s (%s, %up, %u kbps, %s)", p.internet ? "the console over the internet" : p.host.c_str(), p.ps5 ? "PS5" : "PS4",
	    p.resolution, ci.video_profile.bitrate, p.codec == 2 ? "HEVC HDR10" : p.codec == 1 ? "HEVC" : "H.264");
	if(!autoRegist && (minBitrate || lossPermille != 50 || s->priority || ci.enable_keyboard))
		Log(kInfo, "Session options: minimum bitrate %u kbps, loss reported up to %.1f %%, packet priority %s, on-screen keyboard %s", minBitrate,
		    lossPermille / 10.0, s->priority ? "on" : "off", ci.enable_keyboard ? "taken over" : "left to the console");
	SendState(nxe::SessionPhase::Connecting, false, {});

	if(p.internet)
	{
		// PSN handshake + NAT hole punching takes a few seconds; the session starts when it's done.
		s->psnThread = std::thread(&RunPsnConnect, s);
	}
	else
	{
		err = chiaki_session_start(&s->session);
		if(err != CHIAKI_ERR_SUCCESS)
		{
			chiaki_session_fini(&s->session);
			chiaki_opus_decoder_fini(&s->opus);
			chiaki_opus_encoder_fini(&s->mic);
			return fail(std::string("could not start session: ") + chiaki_error_string(err));
		}
		s->started = true;
	}

	// Network numbers once a second while the stream runs.
	s->statsThread = std::thread([s] {
		int ticks = 0;
		while(!s->statsStop.load())
		{
			Sleep(50);
			if(++ticks < 20)
				continue;
			ticks = 0;
			if(!s->streaming.load())
				continue;
			// Read only: these counters are what libchiaki's reports to the console are made from (it
			// resets them itself, five times a second), so the numbers here are a sample of that window.
			uint64_t received = 0, lost = 0;
			chiaki_packet_stats_get(&s->session.stream_connection.packet_stats, false, &received, &lost);
			Writer w(Msg::Stats);
			w.u64(received).u64(lost).u32(static_cast<uint32_t>(s->session.rtt_us)).u64(s->fecFailures.load()).u64(s->keyframeRequests.load());
			w.u32(nxe_console_target_bitrate); // a plain read of a number another thread writes: a stale value is fine here
			Send(w);
		}
	});
}

void SessionStart(Reader &r)
{
	SessionStop(false);
	gPsnRegist = false;
	const nxe::SessionParams p = nxe::ReadSessionParams(r);
	if(!r.ok())
		return SendState(nxe::SessionPhase::Ended, true, "bad session request");
	if(NetSandbox() && (p.internet || !IsLoopback(p.host)))
		return SendState(nxe::SessionPhase::Ended, true, "sandbox: only consoles on this PC");
	StartSession(p, false);
}

// Linking with a console through PSN: the same PSN handshake as internet play, after which the
// console hands over its keys without asking for a code (it trusts the PSN account it is signed in to).
void RegistPsn(Reader &r)
{
	RegistReset();
	SessionStop(false);
	nxe::SessionParams p;
	p.psnToken = r.str();
	r.raw(p.deviceUid, sizeof(p.deviceUid));
	p.ps5 = r.u8() != 0;
	r.raw(p.accountId, sizeof(p.accountId));
	if(!r.ok() || p.psnToken.empty())
		return SendRegistFailure("bad request");
	if(NetSandbox())
		return SendRegistFailure("sandbox: no PlayStation Network", nxe::RegistCode::kPsnConnection);
	p.internet = true;
	p.dualsense = false;
	p.resolution = 720;
	gPsnRegistDone = false;
	gPsnRegist = true;
	Log(kInfo, "Linking with a %s through PSN", p.ps5 ? "PS5" : "PS4");
	StartSession(p, true);
}

uint32_t ToChiakiButtons(uint32_t b)
{
	static const struct {
		uint32_t ours, theirs;
	} map[] = {
		{nxe::kCross, CHIAKI_CONTROLLER_BUTTON_CROSS},         {nxe::kCircle, CHIAKI_CONTROLLER_BUTTON_MOON},
		{nxe::kSquare, CHIAKI_CONTROLLER_BUTTON_BOX},          {nxe::kTriangle, CHIAKI_CONTROLLER_BUTTON_PYRAMID},
		{nxe::kDpadLeft, CHIAKI_CONTROLLER_BUTTON_DPAD_LEFT},  {nxe::kDpadRight, CHIAKI_CONTROLLER_BUTTON_DPAD_RIGHT},
		{nxe::kDpadUp, CHIAKI_CONTROLLER_BUTTON_DPAD_UP},      {nxe::kDpadDown, CHIAKI_CONTROLLER_BUTTON_DPAD_DOWN},
		{nxe::kL1, CHIAKI_CONTROLLER_BUTTON_L1},               {nxe::kR1, CHIAKI_CONTROLLER_BUTTON_R1},
		{nxe::kL3, CHIAKI_CONTROLLER_BUTTON_L3},               {nxe::kR3, CHIAKI_CONTROLLER_BUTTON_R3},
		{nxe::kOptions, CHIAKI_CONTROLLER_BUTTON_OPTIONS},     {nxe::kShare, CHIAKI_CONTROLLER_BUTTON_SHARE},
		{nxe::kTouchpad, CHIAKI_CONTROLLER_BUTTON_TOUCHPAD},   {nxe::kPs, CHIAKI_CONTROLLER_BUTTON_PS},
	};
	uint32_t out = 0;
	for(const auto &m : map)
		if(b & m.ours)
			out |= m.theirs;
	return out;
}

void Pad(Reader &r)
{
	Session *s = gSession.get();
	const nxe::PadState p = nxe::ReadPad(r);
	if(!s || !r.ok() || !s->streaming.load())
		return;
	ChiakiControllerState cs;
	chiaki_controller_state_set_idle(&cs);
	cs.buttons = ToChiakiButtons(p.buttons);
	cs.l2_state = p.l2;
	cs.r2_state = p.r2;
	cs.left_x = p.leftX;
	cs.left_y = p.leftY;
	cs.right_x = p.rightX;
	cs.right_y = p.rightY;
	for(size_t i = 0; i < CHIAKI_CONTROLLER_TOUCHES_MAX; ++i)
	{
		cs.touches[i].id = p.touches[i].id;
		cs.touches[i].x = p.touches[i].x;
		cs.touches[i].y = p.touches[i].y;
	}
	if(p.hasMotion)
		chiaki_orientation_tracker_update(&s->orient, p.gyro[0], p.gyro[1], p.gyro[2], p.accel[0], p.accel[1], p.accel[2], &s->accelZero, false,
		                                  static_cast<uint32_t>(p.motionTimeUs));
	chiaki_orientation_tracker_apply_to_controller_state(&s->orient, &cs);
	chiaki_session_set_controller_state(&s->session, &cs);
}

// The microphone: the first "open" tells the console a microphone is there, after that it is
// opened and muted. (libchiaki's call takes "is muted now": true opens it.)
void Mic(Reader &r)
{
	Session *s = gSession.get();
	const bool live = r.u8() != 0;
	if(!s || !r.ok() || !s->streaming.load())
		return;
	if(live && !s->micConnected)
	{
		if(chiaki_session_connect_microphone(&s->session) != CHIAKI_ERR_SUCCESS)
			return Log(kWarning, "The console did not take the microphone");
		s->micConnected = true;
		Log(kInfo, "Microphone connected");
	}
	if(!s->micConnected)
		return;
	chiaki_session_toggle_microphone(&s->session, live);
	s->micLive = live;
}

void MicAudio(Reader &r)
{
	Session *s = gSession.get();
	if(!s || !s->streaming.load() || !s->micLive)
		return;
	int16_t frame[kMicFrame * 2]; // the message bytes are not aligned for int16
	while(r.left() >= sizeof(frame))
	{
		r.raw(frame, sizeof(frame));
		chiaki_opus_encoder_frame(frame, &s->mic);
	}
}

// The console's on-screen keyboard: only while the console has it open.
void KeyboardText(Reader &r)
{
	Session *s = gSession.get();
	std::string text = r.str();
	if(!s || !r.ok() || !s->streaming.load() || !s->keyboardOpen.load())
		return;
	if(text.size() > nxe::kMaxKeyboardText)
	{
		// Cut at a character boundary: a UTF-8 continuation byte is 10xxxxxx.
		size_t n = nxe::kMaxKeyboardText;
		while(n > 0 && (static_cast<unsigned char>(text[n]) & 0xC0) == 0x80)
			--n;
		text.resize(n);
	}
	if(const size_t zero = text.find('\0'); zero != std::string::npos)
		text.resize(zero); // libchiaki takes a C string
	chiaki_session_keyboard_set_text(&s->session, text.c_str());
}

void KeyboardClose(bool accept)
{
	Session *s = gSession.get();
	if(!s || !s->streaming.load() || !s->keyboardOpen.load())
		return;
	if(accept)
		chiaki_session_keyboard_accept(&s->session);
	else
		chiaki_session_keyboard_reject(&s->session);
}

// ------------------------------------------------------------------------------------------------
// Developer check ("nixani-engine.exe --selftest"): the parts of linking, waking and internet play that
// can be checked without a console or a network. Sockets only on 127.0.0.1. Prints one line per check
// and returns the number that failed.

int SelfTest()
{
	gLogToStdout = true;
	int failed = 0, total = 0;
	auto check = [&](bool ok, const std::string &what) {
		++total;
		if(!ok)
			++failed;
		std::printf("%s %s\n", ok ? "ok  " : "FAIL", what.c_str());
	};
	chiaki_log_init(&gLog, CHIAKI_LOG_ALL & ~(CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG), &OnChiakiLog, nullptr);
	if(chiaki_lib_init() != CHIAKI_ERR_SUCCESS)
	{
		std::printf("FAIL libchiaki init\n");
		return 1;
	}

	// C1: a "would block" answer after the socket was reported readable is waited out, not taken as a
	// broken connection. Two UDP sockets on 127.0.0.1 talk RUDP (the PSN connection's protocol); the
	// first two receives are made to answer WSAEWOULDBLOCK.
	{
		SOCKET a = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP), b = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
		sockaddr_in sa{}, sb{};
		sa.sin_family = sb.sin_family = AF_INET;
		sa.sin_addr.s_addr = sb.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
		int len = sizeof(sa);
		bool ready = bind(a, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0 && bind(b, reinterpret_cast<sockaddr *>(&sb), sizeof(sb)) == 0 &&
		             getsockname(a, reinterpret_cast<sockaddr *>(&sa), &len) == 0 && (len = sizeof(sb), getsockname(b, reinterpret_cast<sockaddr *>(&sb), &len) == 0) &&
		             connect(a, reinterpret_cast<sockaddr *>(&sb), sizeof(sb)) == 0 && connect(b, reinterpret_cast<sockaddr *>(&sa), sizeof(sa)) == 0;
		ChiakiRudp ra = ready ? chiaki_rudp_init(&a, &gLog) : nullptr;
		ChiakiRudp rb = ready ? chiaki_rudp_init(&b, &gLog) : nullptr;
		check(ra && rb, "two RUDP ends on 127.0.0.1");
		if(ra && rb)
		{
			check(chiaki_rudp_send_init_message(rb) == CHIAKI_ERR_SUCCESS, "RUDP init message sent");
			nxe_spurious_wakeups = 0;
			nxe_inject_wouldblock = 2;
			RudpMessage m{};
			const ChiakiErrorCode err = chiaki_rudp_select_recv(ra, 1500, &m);
			check(err == CHIAKI_ERR_SUCCESS && m.type == INIT_REQUEST,
			      std::string("C1: receive after two WSAEWOULDBLOCK answers succeeds (") + chiaki_error_string(err) + ")");
			check(nxe_spurious_wakeups == 2 && nxe_inject_wouldblock == 0, "C1: both were counted as spurious wakeups (" + std::to_string(nxe_spurious_wakeups) + ")");
			if(err == CHIAKI_ERR_SUCCESS)
				chiaki_rudp_message_pointers_free(&m);
			// Nothing sent: the wait ends as a timeout, not as a network error.
			const ChiakiErrorCode quiet = chiaki_rudp_select_recv(ra, 1500, &m);
			check(quiet == CHIAKI_ERR_TIMEOUT, std::string("C1: nothing to read ends as a timeout (") + chiaki_error_string(quiet) + ")");
			nxe_inject_wouldblock = 0;
		}
		if(ra)
			chiaki_rudp_fini(ra); // closes its socket
		else
			closesocket(a);
		if(rb)
			chiaki_rudp_fini(rb);
		else
			closesocket(b);
	}

	// C14: STUN answers with a private address are skipped.
	{
		const struct {
			const char *address;
			bool isPrivate;
		} cases[] = {{"10.1.2.3", true},   {"172.16.0.1", true},  {"172.31.255.1", true}, {"172.32.0.1", false},  {"192.168.1.1", true},
		             {"100.64.0.1", true}, {"100.127.9.9", true}, {"100.128.0.1", false}, {"169.254.3.4", true}, {"127.0.0.1", true},
		             {"8.8.8.8", false},   {"203.0.113.5", false}, {"81.2.69.160", false}, {"not an address", false}};
		bool all = true;
		std::string wrong;
		for(const auto &c : cases)
			if((nxe_stun_address_is_private(c.address) != 0) != c.isPrivate)
			{
				all = false;
				wrong += std::string(" ") + c.address;
			}
		check(all, "C14: private STUN answers recognised (10/8, 172.16/12, 192.168/16, 100.64/10, link-local, loopback)" + wrong);
	}

	// C3: where a wake goes.
	{
		const uint8_t mac[6] = {0xaa, 0xbb, 0xcc, 0x00, 0x11, 0x22}, other[6] = {1, 2, 3, 4, 5, 6}, none[6] = {};
		std::vector<Neighbour> table(3);
		table[0].address = "192.168.1.20";
		std::memcpy(table[0].mac, mac, 6);
		table[1].address = "192.168.1.23";
		std::memcpy(table[1].mac, mac, 6);
		table[1].reachable = true;
		table[2].address = "192.168.1.30";
		std::memcpy(table[2].mac, other, 6);
		table[2].reachable = true;
		check(PickNeighbour(table, mac) == "192.168.1.23", "C3: neighbour table: the reachable row for the console's MAC wins");
		check(PickNeighbour({table[0]}, mac) == "192.168.1.20", "C3: neighbour table: a stale row is used when it is the only one");
		check(PickNeighbour(table, none).empty() && PickNeighbour({table[2]}, mac).empty(), "C3: neighbour table: no MAC / not there = nothing");

		Subnet wifi;
		wifi.adapter = "Wi-Fi";
		inet_pton(AF_INET, "192.168.1.5", &wifi.address);
		inet_pton(AF_INET, "255.255.255.0", &wifi.mask);
		wifi.broadcast.s_addr = wifi.address.s_addr | ~wifi.mask.s_addr;
		auto list = [](const std::vector<WakeTarget> &t) {
			std::string s;
			for(const WakeTarget &w : t)
				s += (s.empty() ? "" : " ") + w.address;
			return s;
		};
		std::vector<WakeTarget> t = ChooseWakeTargets("192.168.1.20", "192.168.1.23", {wifi}, false);
		check(list(t) == "192.168.1.23 192.168.1.20 192.168.1.255", "C3: wake goes to the neighbour-table address, the saved one and the subnet broadcast: " + list(t));
		t = ChooseWakeTargets("", "", {wifi}, false);
		check(list(t) == "192.168.1.255", "C3: linked through PSN, never seen here (no address): the subnet broadcast: " + list(t));
		t = ChooseWakeTargets("", "", {}, false);
		check(list(t) == "255.255.255.255", "C3: no address and no subnet found: 255.255.255.255: " + list(t));
		t = ChooseWakeTargets("192.168.1.23", "192.168.1.23", {}, false);
		check(list(t) == "192.168.1.23", "C3: the same address twice is sent to once: " + list(t));
		t = ChooseWakeTargets("fe80::1", "", {wifi}, false);
		check(list(t) == "192.168.1.255", "C9: an IPv6 address is left out: " + list(t));
		t = ChooseWakeTargets("192.168.1.20", "192.168.1.23", {wifi}, true);
		check(t.empty(), "sandbox: nothing leaves this PC");
		t = ChooseWakeTargets("127.0.0.1", "", {wifi}, true);
		check(list(t) == "127.0.0.1", "sandbox: 127.0.0.1 only: " + list(t));
		std::string seen;
		for(const Subnet &s : LocalSubnets())
			seen += (seen.empty() ? "" : ", ") + Ipv4Text(s.broadcast) + " ('" + s.adapter + "')";
		std::printf("info this PC's subnets (read only, nothing sent): %s\n", seen.empty() ? "none" : seen.c_str());
		check(LooksLikeVpn("NordLynx NordLynx Tunnel", IF_TYPE_ETHERNET_CSMACD) && LooksLikeVpn("x", IF_TYPE_PROP_VIRTUAL) &&
		          !LooksLikeVpn("Wi-Fi Intel(R) Wi-Fi 6 AX200 160MHz", IF_TYPE_IEEE80211) && !LooksLikeVpn("Ethernet Realtek PCIe 2.5GbE", IF_TYPE_ETHERNET_CSMACD),
		      "C8: VPN adapters are told from home network ones");
	}

	// C2 / C12 / C14: failure codes.
	{
		check(std::string(RegistCodeForStage(1)) == nxe::RegistCode::kNoAnswer && std::string(RegistCodeForStage(3)) == nxe::RegistCode::kConnectFailed &&
		          std::string(RegistCodeForStage(5)) == nxe::RegistCode::kRefused && std::string(RegistCodeForStage(7)) == nxe::RegistCode::kPsnConnection &&
		          std::string(RegistCodeForStage(0)) == nxe::RegistCode::kBadResponse,
		      "C12: link stages become codes");
		nxe_psn_regist_timed_out = 1;
		check(SessionCodeFor(CHIAKI_QUIT_REASON_PSN_REGIST_FAILED) == nxe::SessionCode::kPsnTimeout, "C2: a PSN link that ran out of time is psn-timeout");
		nxe_psn_regist_timed_out = 0;
		nxe_regist_reason = nxe::kReasonUnknownPsnAccount;
		check(SessionCodeFor(CHIAKI_QUIT_REASON_PSN_REGIST_FAILED) == "psn-regist:80108b02", "C2: a refused PSN link carries the console's reason");
		nxe_regist_reason = 0;
		check(SessionCodeFor(CHIAKI_QUIT_REASON_SESSION_REQUEST_RP_IN_USE) == nxe::SessionCode::kInUse && SessionCodeFor(CHIAKI_QUIT_REASON_STOPPED).empty(),
		      "C15: in use / stopped");
		check(RegistCodeForPsnEnd("internet:console-start:timeout") == "internet:console-start:timeout" && RegistCodeForPsnEnd("psn-timeout") == nxe::RegistCode::kPsnTimeout,
		      "C13: a PSN link that did not reach the console says which step");
		check(std::string(ErrorWord(CHIAKI_ERR_TIMEOUT)) == "timeout" && std::string(ErrorWord(CHIAKI_ERR_HTTP_NONOK)) == "http" &&
		          std::string(ErrorWord(CHIAKI_ERR_HOST_UNREACH)) == "unreachable",
		      "C14: error words");
	}
	std::printf("%d of %d checks failed\n", failed, total);
	return failed;
}

// ------------------------------------------------------------------------------------------------

void Dispatch(Msg type, Reader &r)
{
	switch(type)
	{
		case Msg::Hello: {
			const uint32_t version = r.u32();
			if(version < nxe::kProtocolVersion)
				Log(kWarning,
				    "The client speaks protocol %u, older than this engine's %u: it works as before, and what came after its version stays off. "
				    "Update the client to use it",
				    version, nxe::kProtocolVersion);
			else if(version > nxe::kProtocolVersion)
				Log(kWarning,
				    "The client speaks protocol %u, newer than this engine's %u: messages and options this engine does not know are ignored. "
				    "Update the engine to use them",
				    version, nxe::kProtocolVersion);
			Writer w(Msg::HelloReply);
			w.u32(nxe::kProtocolVersion).str("nixani-engine " NXE_VERSION);
			Send(w);
			break;
		}
		case Msg::DiscoveryStart: DiscoveryStart(r); break;
		case Msg::DiscoveryStop: DiscoveryStop(); break;
		case Msg::Wake: Wake(r); break;
		case Msg::RegistStart: RegistStart(r); break;
		case Msg::RegistPsn: RegistPsn(r); break;
		case Msg::RegistCancel:
			RegistReset();
			if(gPsnRegist.load()) // also how the client says "thank you" after a RegistResult
			{
				gPsnRegistDone = true; // nothing more to report about it
				SessionStop(false);
				gPsnRegist = false;
			}
			break;
		case Msg::ListDevices: {
			const uint32_t id = r.u32();
			ListDevices(id, r.str());
			break;
		}
		case Msg::NewDeviceUid: NewDeviceUid(r.u32()); break;
		case Msg::SessionStart: SessionStart(r); break;
		case Msg::SessionStop: {
			// Engine 1.3.2: an optional byte asks for rest mode first (the player chose it when ending the stream).
			const bool rest = r.left() >= 1 && r.u8() != 0;
			if(rest && gSession && gSession->started && gSession->streaming)
			{
				const ChiakiErrorCode err = chiaki_session_goto_bed(&gSession->session);
				Log(kInfo, "Rest mode asked of the console before stopping (%s)", err == CHIAKI_ERR_SUCCESS ? "sent" : chiaki_error_string(err));
				Sleep(300); // the control connection sends it on its own thread: time for it to go out before the stop
			}
			SessionStop(true);
			break;
		}
		case Msg::Pad: Pad(r); break;
		case Msg::Mic: Mic(r); break;
		case Msg::MicAudio: MicAudio(r); break;
		case Msg::KeyboardText: KeyboardText(r); break;
		case Msg::KeyboardAccept: KeyboardClose(true); break;
		case Msg::KeyboardReject: KeyboardClose(false); break;
		case Msg::LoginPin: {
			const std::string pin = r.str();
			if(gSession && gSession->init)
				chiaki_session_set_login_pin(&gSession->session, reinterpret_cast<const uint8_t *>(pin.data()), pin.size());
			break;
		}
		case Msg::RequestKeyframe:
			if(gSession && gSession->streaming.load())
			{
				chiaki_session_request_idr(&gSession->session);
				gSession->keyframeRequests.fetch_add(1);
			}
			break;
		case Msg::Ping: {
			const uint64_t clientTime = r.u64();
			const uint32_t echo = std::min<uint32_t>(r.u32(), 4u * 1024 * 1024);
			const std::vector<uint8_t> zeros(echo);
			Writer w(Msg::Pong);
			w.u64(clientTime).u64(static_cast<uint64_t>(Qpc())).raw(zeros.data(), zeros.size());
			Send(w);
			break;
		}
		default: {
			// A newer client's message: say so once per number, then ignore it.
			static std::vector<uint16_t> told;
			const auto number = static_cast<uint16_t>(type);
			if(std::find(told.begin(), told.end(), number) == told.end() && told.size() < 32)
			{
				told.push_back(number);
				Log(kWarning, "Message %u is not known to this engine (protocol %u): ignored", number, nxe::kProtocolVersion);
			}
			break;
		}
	}
}

} // namespace

int main(int argc, char **argv)
{
	if(argc >= 2 && std::strcmp(argv[1], "--version") == 0)
	{
		std::printf("nixani-engine %s (protocol %u)\n", NXE_VERSION, nxe::kProtocolVersion);
		return 0;
	}
	if(argc >= 3 && std::strcmp(argv[1], "--qostest") == 0)
		return QosTest(argv[2]);
	if(argc >= 2 && std::strcmp(argv[1], "--selftest") == 0)
		return SelfTest();

	// The protocol owns the real standard output. Anything a library prints with printf goes nowhere
	// instead of into the message stream.
	const HANDLE in = GetStdHandle(STD_INPUT_HANDLE);
	if(!DuplicateHandle(GetCurrentProcess(), GetStdHandle(STD_OUTPUT_HANDLE), GetCurrentProcess(), &gOut, 0, FALSE, DUPLICATE_SAME_ACCESS) ||
	   in == nullptr || in == INVALID_HANDLE_VALUE)
	{
		std::fprintf(stderr, "nixani-engine is started by a client program and talks to it over stdin/stdout (see PROTOCOL.md).\n");
		return 2;
	}
	FILE *nul = nullptr;
	freopen_s(&nul, "NUL", "w", stdout);

	chiaki_log_init(&gLog, CHIAKI_LOG_ALL & ~(CHIAKI_LOG_VERBOSE | CHIAKI_LOG_DEBUG), &OnChiakiLog, nullptr);
	const ChiakiErrorCode err = chiaki_lib_init();
	if(err != CHIAKI_ERR_SUCCESS)
	{
		Log(kError, "libchiaki init failed: %s", chiaki_error_string(err));
		return 1;
	}

	// Commands, one frame after another, until the client closes the pipe.
	std::vector<uint8_t> buf;
	std::vector<uint8_t> chunk(64 * 1024);
	for(;;)
	{
		DWORD n = 0;
		if(!ReadFile(in, chunk.data(), static_cast<DWORD>(chunk.size()), &n, nullptr) || n == 0)
			break;
		buf.insert(buf.end(), chunk.begin(), chunk.begin() + n);
		size_t pos = 0;
		while(buf.size() - pos >= 6)
		{
			uint32_t size = 0;
			std::memcpy(&size, buf.data() + pos, 4);
			if(size < 2 || size > nxe::kMaxFrame)
				return 3; // not our protocol
			if(buf.size() - pos < 4 + static_cast<size_t>(size))
				break;
			uint16_t type = 0;
			std::memcpy(&type, buf.data() + pos + 4, 2);
			Reader r(buf.data() + pos + 6, size - 2);
			Dispatch(static_cast<Msg>(type), r);
			pos += 4 + static_cast<size_t>(size);
		}
		buf.erase(buf.begin(), buf.begin() + static_cast<ptrdiff_t>(pos));
	}
	SessionStop(false);
	RegistReset();
	DiscoveryStop();
	return 0;
}
