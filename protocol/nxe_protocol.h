// SPDX-License-Identifier: MIT
//
// Nixani Engine protocol, version 4.
//
// Copyright (c) 2026 Nixani
//
// Permission is hereby granted, free of charge, to any person obtaining a copy of this file, to
// deal in it without restriction, including without limitation the rights to use, copy, modify,
// merge, publish, distribute, sublicense, and/or sell copies of it, subject to the following
// conditions: the above copyright notice and this permission notice shall be included in all
// copies or substantial portions of the file. THE FILE IS PROVIDED "AS IS", WITHOUT WARRANTY OF
// ANY KIND.
//
// This header only describes the messages a client and the engine exchange (see PROTOCOL.md).
// It contains no engine code. It is MIT-licensed so that any program, under any licence, can
// speak the protocol; the engine itself is AGPL-3.0.
//
// Transport: the client starts the engine and talks to it over the engine's standard input
// (client -> engine) and standard output (engine -> client). Both carry a stream of frames:
//
//     u32 size      number of bytes that follow (type + payload)
//     u16 type      one of nxe::Msg
//     ...  payload  fields in the order listed at each message, little-endian, no padding
//
// Field types: u8 / u16 / u32 / u64 / i32 / f32; `str` = u32 length + UTF-8 bytes; `bytes N` =
// exactly N bytes; `blob` = everything up to the end of the frame.

#pragma once

#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace nxe {

// 2: Mic and MicAudio. 3: RegistPsn and RegistProgress. 4: four more SessionParams fields (minimum bitrate,
// loss report limit, packet priority, keyboard), the console's on-screen keyboard (KeyboardText / Accept /
// Reject, KeyboardOpen / TextChanged / Closed) and consoleTargetBitrate at the end of Stats.
// 5: linking, waking and internet play say why they failed: WakeResult (and the console's MAC in Wake),
// extra search addresses in DiscoveryStart, a failure code in RegistResult and SessionState.
// Everything a newer side adds sits at the end of a payload or is a new message number, and an unknown
// message number is ignored: an older client and a newer engine (or the other way round) keep working,
// with what the older side does not know switched off.
constexpr uint32_t kProtocolVersion = 5;
constexpr uint32_t kMaxFrame = 16u * 1024 * 1024; // a frame larger than this is a broken stream

enum class Msg : uint16_t {
	// ---- client -> engine ----
	Hello = 1,           // u32 protocolVersion
	DiscoveryStart = 10, // (none)  consoles on the local network are reported with Hosts until stopped.
	                     //   Since version 5 optionally u32 count, count x str address: also searched there
	                     //   directly (consoles seen before, for networks that do not pass broadcasts).
	                     //   Sent again while running: the search restarts with the new addresses.
	DiscoveryStop = 11,  // (none)
	Wake = 12,           // str address, bytes 16 registKey, u8 ps5; since version 5 also bytes 6 mac (zeros = not
	                     //   known) -> WakeResult. The engine also wakes at the address Windows' neighbour table
	                     //   has for that MAC and at each local subnet's broadcast address.
	RegistStart = 20,    // str address, u32 target, bytes 8 accountId, u32 linkCode, u32 consolePin
	RegistCancel = 21,   // (none)
	RegistPsn = 22,      // str psnToken, bytes 32 consoleUid (from DevicesResult), u8 ps5, bytes 8 accountId
	                     //   links with a console through PSN: no code, no shared network -> RegistProgress, RegistResult
	ListDevices = 30,    // u32 requestId, str psnToken        -> DevicesResult
	NewDeviceUid = 31,   // u32 requestId                      -> DeviceUid
	SessionStart = 40,   // see SessionParams
	SessionStop = 41,    // (none); engine 1.3.2+: optional u8 rest (1 = put the console in rest mode first) -> SessionStopped
	Pad = 42,            // see PadState
	LoginPin = 43,       // str pin
	RequestKeyframe = 44, // (none)
	Mic = 45,            // u8 live: 1 = the microphone is open, 0 = muted. The first "open" connects it to the console.
	MicAudio = 46,       // blob: 48 kHz stereo signed 16-bit samples, a whole number of 480-sample (10 ms) frames
	KeyboardText = 47,   // str text (UTF-8): replaces the text in the console's on-screen keyboard. Only between
	                     //   KeyboardOpen and KeyboardClosed -> KeyboardTextChanged
	KeyboardAccept = 48, // (none) finishes the entry with the text as it stands (the keyboard's "done")
	KeyboardReject = 49, // (none) closes the console's keyboard without taking the text
	Ping = 50,           // u64 clientTime, u32 echoBytes      -> Pong

	// ---- engine -> client ----
	HelloReply = 101,     // u32 protocolVersion, str engineVersion
	Log = 102,            // u8 level (0 error, 1 warning, 2 info, 3 debug), str text
	Hosts = 110,          // u32 count, then per console: u8 state (0 unknown, 1 on, 2 rest mode), str name, str address,
	                      //   str hostId, str systemVersion, str runningApp, u8 ps5, u32 target
	WakeResult = 111,     // (version 5) u8 ok, str code (see WakeCode), str neighbourAddress (where Windows' neighbour
	                      //   table has the console, "" = not there), u32 unicastSent, u32 broadcastSent, str detail
	                      //   (the addresses it went to, for the log)
	RegistResult = 120,   // u8 ok, str error, then if ok: str nickname, bytes 6 mac, u32 target, bytes 16 registKey,
	                      //   bytes 16 rpKey, u32 rpKeyType, u32 consolePin; if not ok, since version 5: str code
	                      //   (see RegistCode), u32 consoleReason (RP-Application-Reason, 0 = none), u32 httpCode
	RegistProgress = 121, // str text: what RegistPsn is doing right now
	DevicesResult = 130,  // u32 requestId, str error, u32 count, then per device: str name, bytes 32 uid, u8 ps5, u8 remotePlayEnabled
	DeviceUid = 131,      // u32 requestId, str uid
	SessionState = 140,   // u8 state (SessionPhase), u8 isError, str text; since version 5 also str code: why it ended
	                      //   (see SessionCode; "" = no more to say)
	Video = 141,          // u64 engineTime, i32 framesLost, u8 recovered, blob: one complete compressed frame
	AudioFormat = 142,    // u32 channels, u32 sampleRate
	Audio = 143,          // blob: interleaved signed 16-bit samples
	Haptics = 144,        // blob: 3 kHz stereo signed 16-bit samples for the controller's actuators
	Rumble = 145,         // u8 left, u8 right
	TriggerEffects = 146, // u8 typeLeft, u8 typeRight, bytes 10 left, bytes 10 right
	Intensity = 147,      // u8 haptics, u8 triggers   (0 off, 1 weak, 2 medium, 3 strong)
	LoginPinRequest = 148, // u8 previousPinWasWrong
	Nickname = 149,       // str name
	CantDisplay = 150,    // u8 on: the console shows content it does not stream
	Stats = 151,          // u64 packetsReceived, u64 packetsLost (both since the last Stats), u32 rttMicroseconds,
	                      //   u64 fecFailures, u64 keyframeRequests (both since the session started),
	                      //   u32 consoleTargetBitrate (since version 4: the bitrate the console last said it is
	                      //   aiming for, as the console names it, believed kbps; 0 = it has not said yet)
	SessionStopped = 152, // (none)
	// The console's on-screen keyboard (only with SessionParams.keyboard = 1).
	KeyboardOpen = 153,        // str text: the console opened its keyboard; text = what the field already holds
	KeyboardTextChanged = 154, // str text: the text as the console holds it now (its answer to KeyboardText)
	KeyboardClosed = 155,      // (none) the console closed its keyboard
	Pong = 160,           // u64 clientTime, u64 engineTime, blob: echoBytes zero bytes
};

// SessionState.state
enum class SessionPhase : uint8_t {
	Connecting = 1, // text = what is happening (internet play has several steps)
	Streaming = 2,
	Ended = 3,      // text = why; isError tells a failure from a normal end
};

// Failure codes (version 5). Plain words a client maps to its own text; the engine's text stays for the log.
// WakeResult.code
namespace WakeCode {
constexpr const char *kOk = "";
constexpr const char *kBadKey = "bad-key";     // the stored registration key is not 8 hex digits: link again
constexpr const char *kNoTarget = "no-target"; // no address and no network adapter to send to
constexpr const char *kSendFailed = "send-failed"; // nothing could be sent (socket error, network down)
} // namespace WakeCode
// RegistResult.code (failure)
namespace RegistCode {
constexpr const char *kNoAnswer = "no-answer";       // no answer to the search (no RES3 / RES2)
constexpr const char *kSearchFailed = "search-failed"; // the search could not be sent (no network)
constexpr const char *kConnectFailed = "connect-failed"; // it answered the search, but took no connection for the request
constexpr const char *kNoResponse = "no-response";   // the request went out, no answer came
constexpr const char *kRefused = "refused";          // the console said no: consoleReason / httpCode say why
constexpr const char *kBadResponse = "bad-response"; // an answer that could not be read
constexpr const char *kPsnConnection = "psn-connection"; // through PSN: the direct connection to it broke during the exchange
constexpr const char *kPsnTimeout = "psn-timeout";   // through PSN: reached, but it did not hand over its keys in time
// through PSN and not reached at all: the code is the one internet play has, "internet:<step>:<error>" (SessionCode)
constexpr const char *kCancelled = "cancelled";
constexpr const char *kBadRequest = "bad-request";
} // namespace RegistCode
// SessionState.code (Ended). Internet play steps come as "internet:<step>:<error>", step one of upnp, psn-session,
// offer, console-start, punch, session-start; error one of timeout, http, unreachable, refused, canceled, network, other.
namespace SessionCode {
constexpr const char *kInUse = "in-use";         // Remote Play is already in use (another device streams)
constexpr const char *kRefused = "refused";      // the console refused the session request
constexpr const char *kCrash = "crash";          // Remote Play on the console crashed
constexpr const char *kVersion = "version";      // version mismatch (the console needs an update, or the other way round)
constexpr const char *kPsnRegist = "psn-regist"; // internet play: the console's keys did not come through PSN
constexpr const char *kPsnTimeout = "psn-timeout"; // ... the same, ran out of time
constexpr const char *kDisconnected = "disconnected"; // the stream stopped arriving
constexpr const char *kCtrl = "ctrl";            // the control connection failed
constexpr const char *kLoginRefused = "login-refused"; // engine 1.3.2+: the console turned the session down at its sign-in
                                                     // step (Ctrl login state other than success or PIN; no session id follows)
constexpr const char *kInternet = "internet";    // prefix, see above
} // namespace SessionCode
// RP-Application-Reason values the console sends with a refusal (RegistResult.consoleReason).
constexpr uint32_t kReasonWrongCode = 0x80108b09;
constexpr uint32_t kReasonUnknownPsnAccount = 0x80108b02;
constexpr uint32_t kReasonInUse = 0x80108b10;
constexpr uint32_t kReasonCrash = 0x80108b15;
constexpr uint32_t kReasonRpVersion = 0x80108b11;

// Times are QueryPerformanceCounter ticks: the same clock in both processes.

// Controller buttons (PadState.buttons).
enum PadButton : uint32_t {
	kDpadUp = 1u << 0,
	kDpadDown = 1u << 1,
	kDpadLeft = 1u << 2,
	kDpadRight = 1u << 3,
	kCross = 1u << 4,
	kCircle = 1u << 5,
	kSquare = 1u << 6,
	kTriangle = 1u << 7,
	kL1 = 1u << 8,
	kR1 = 1u << 9,
	kL3 = 1u << 10,
	kR3 = 1u << 11,
	kShare = 1u << 12,
	kOptions = 1u << 13,
	kTouchpad = 1u << 14,
	kPs = 1u << 15,
};

// Touchpad coordinates run from 0 to these.
constexpr uint16_t kTouchpadMaxX = 1919, kTouchpadMaxY = 1079;

struct PadTouch {
	int8_t id = -1; // -1 = no finger in this slot; otherwise 0..127, a new number for every new touch
	uint16_t x = 0, y = 0;
};

// One controller state. Every Pad message becomes one update to the console, in order.
// Wire layout: u32 buttons, u8 l2, u8 r2, i16 leftX, i16 leftY, i16 rightX, i16 rightY,
//   2 x (i8 id, u16 x, u16 y), u8 hasMotion, f32 gyro[3], f32 accel[3], u64 motionTimeUs
struct PadState {
	uint32_t buttons = 0;
	uint8_t l2 = 0, r2 = 0;
	int16_t leftX = 0, leftY = 0, rightX = 0, rightY = 0;
	PadTouch touches[2];
	// A motion sensor sample (gyro rad/s, accelerometer in g, its time in microseconds). The engine
	// turns the samples into the orientation the console wants. hasMotion = 0: no new sample.
	bool hasMotion = false;
	float gyro[3] = {0, 0, 0};
	float accel[3] = {0, 1, 0};
	uint64_t motionTimeUs = 0;
};

// SessionStart payload, in this order.
struct SessionParams {
	std::string host;          // address on the local network (ignored for internet play)
	bool ps5 = true;
	uint8_t registKey[16] = {}; // from RegistResult
	uint8_t rpKey[16] = {};
	uint8_t accountId[8] = {};
	uint32_t resolution = 1080; // 360, 540, 720 or 1080
	uint32_t fps = 60;          // 30 or 60
	uint32_t bitrateKbps = 0;   // 0 = the default for the resolution
	uint8_t codec = 0;          // 0 H.264, 1 HEVC, 2 HEVC HDR10
	bool dualsense = true;      // ask for haptics and adaptive trigger data
	bool internet = false;      // connect through PSN instead of the local network
	std::string psnToken;       // internet play: Remote Play access token
	uint8_t deviceUid[32] = {}; // internet play: the console's uid from DevicesResult
	// Since version 4. A client that does not send them gets these defaults, which are how version 3 behaved.
	uint32_t minBitrateKbps = 0;      // the lowest bitrate the console is asked to keep ("minBandwidth" of the
	                                  //   stream request); 0 = none. Never above bitrateKbps
	uint32_t lossReportPermille = 50; // the most packet loss the console is ever told about, in 1/1000 (50 = 5 %).
	                                  //   0 = it is never told about loss, so it has no reason to lower the quality
	bool priority = false;            // mark what this PC sends to the console as high priority (DSCP, for Wi-Fi)
	bool keyboard = false;            // take over the console's on-screen keyboard (KeyboardOpen and the rest)
};

// The limits both sides hold the numbers above to.
constexpr uint32_t kMaxBitrateKbps = 100000;    // what libchiaki's own program offers at most; the console may send less
constexpr uint32_t kMaxLossReportPermille = 1000;
constexpr size_t kMaxKeyboardText = 4096;       // bytes of UTF-8 in one KeyboardText

// ---------------------------------------------------------------------------------------------
// Reading and writing payloads.

class Writer {
public:
	explicit Writer(Msg type)
	{
		data_.resize(6);
		const uint16_t t = static_cast<uint16_t>(type);
		std::memcpy(data_.data() + 4, &t, 2);
	}
	Writer &u8(uint8_t v) { return raw(&v, 1); }
	Writer &u16(uint16_t v) { return raw(&v, 2); }
	Writer &u32(uint32_t v) { return raw(&v, 4); }
	Writer &u64(uint64_t v) { return raw(&v, 8); }
	Writer &i32(int32_t v) { return raw(&v, 4); }
	Writer &f32(float v) { return raw(&v, 4); }
	Writer &str(const std::string &s) { return u32(static_cast<uint32_t>(s.size())).raw(s.data(), s.size()); }
	Writer &raw(const void *p, size_t n)
	{
		const auto *b = static_cast<const uint8_t *>(p);
		data_.insert(data_.end(), b, b + n);
		return *this;
	}
	// The complete frame, ready to be written in one piece.
	const std::vector<uint8_t> &frame()
	{
		const uint32_t size = static_cast<uint32_t>(data_.size() - 4);
		std::memcpy(data_.data(), &size, 4);
		return data_;
	}

private:
	std::vector<uint8_t> data_;
};

class Reader {
public:
	Reader(const uint8_t *p, size_t n) : p_(p), end_(p + n) {}
	bool ok() const { return ok_; }
	size_t left() const { return static_cast<size_t>(end_ - p_); }
	const uint8_t *here() const { return p_; }
	uint8_t u8() { return get<uint8_t>(); }
	uint16_t u16() { return get<uint16_t>(); }
	uint32_t u32() { return get<uint32_t>(); }
	uint64_t u64() { return get<uint64_t>(); }
	int32_t i32() { return get<int32_t>(); }
	float f32() { return get<float>(); }
	std::string str()
	{
		const uint32_t n = u32();
		if(!ok_ || n > left())
		{
			ok_ = false;
			return {};
		}
		std::string s(reinterpret_cast<const char *>(p_), n);
		p_ += n;
		return s;
	}
	void raw(void *out, size_t n)
	{
		if(n > left())
		{
			ok_ = false;
			std::memset(out, 0, n);
			return;
		}
		std::memcpy(out, p_, n);
		p_ += n;
	}

private:
	template <typename T> T get()
	{
		T v{};
		raw(&v, sizeof(T));
		return v;
	}
	const uint8_t *p_, *end_;
	bool ok_ = true;
};

inline void WritePad(Writer &w, const PadState &s)
{
	w.u32(s.buttons).u8(s.l2).u8(s.r2).u16(static_cast<uint16_t>(s.leftX)).u16(static_cast<uint16_t>(s.leftY));
	w.u16(static_cast<uint16_t>(s.rightX)).u16(static_cast<uint16_t>(s.rightY));
	for(const PadTouch &t : s.touches)
		w.u8(static_cast<uint8_t>(t.id)).u16(t.x).u16(t.y);
	w.u8(s.hasMotion ? 1 : 0);
	for(float v : s.gyro)
		w.f32(v);
	for(float v : s.accel)
		w.f32(v);
	w.u64(s.motionTimeUs);
}

inline PadState ReadPad(Reader &r)
{
	PadState s;
	s.buttons = r.u32();
	s.l2 = r.u8();
	s.r2 = r.u8();
	s.leftX = static_cast<int16_t>(r.u16());
	s.leftY = static_cast<int16_t>(r.u16());
	s.rightX = static_cast<int16_t>(r.u16());
	s.rightY = static_cast<int16_t>(r.u16());
	for(PadTouch &t : s.touches)
	{
		t.id = static_cast<int8_t>(r.u8());
		t.x = r.u16();
		t.y = r.u16();
	}
	s.hasMotion = r.u8() != 0;
	for(float &v : s.gyro)
		v = r.f32();
	for(float &v : s.accel)
		v = r.f32();
	s.motionTimeUs = r.u64();
	return s;
}

inline void WriteSessionParams(Writer &w, const SessionParams &p)
{
	w.str(p.host).u8(p.ps5).raw(p.registKey, 16).raw(p.rpKey, 16).raw(p.accountId, 8);
	w.u32(p.resolution).u32(p.fps).u32(p.bitrateKbps).u8(p.codec).u8(p.dualsense).u8(p.internet);
	w.str(p.psnToken).raw(p.deviceUid, 32);
	w.u32(p.minBitrateKbps).u32(p.lossReportPermille).u8(p.priority).u8(p.keyboard);
}

inline SessionParams ReadSessionParams(Reader &r)
{
	SessionParams p;
	p.host = r.str();
	p.ps5 = r.u8() != 0;
	r.raw(p.registKey, 16);
	r.raw(p.rpKey, 16);
	r.raw(p.accountId, 8);
	p.resolution = r.u32();
	p.fps = r.u32();
	p.bitrateKbps = r.u32();
	p.codec = r.u8();
	p.dualsense = r.u8() != 0;
	p.internet = r.u8() != 0;
	p.psnToken = r.str();
	r.raw(p.deviceUid, 32);
	// Version 4 fields: absent from an older client, whose stream then runs as it always did.
	if(r.ok() && r.left() >= 10)
	{
		p.minBitrateKbps = r.u32();
		p.lossReportPermille = r.u32();
		p.priority = r.u8() != 0;
		p.keyboard = r.u8() != 0;
	}
	return p;
}

} // namespace nxe
