# Nixani Engine protocol (version 5)

The engine is a program without a window. A client program starts it and talks to it through the
engine's standard input and standard output. Any program in any language can be a client; the
header [`protocol/nxe_protocol.h`](protocol/nxe_protocol.h) with the message numbers and a small
reader / writer is MIT-licensed for that purpose.

## Frames

Both directions carry a stream of frames, little-endian, no padding:

| Field | Type | Meaning |
|---|---|---|
| size | u32 | number of bytes that follow (type + payload) |
| type | u16 | message number |
| payload | | the fields of that message, in order |

Field types: `u8` `u16` `u32` `u64` `i32` `f32`; `str` = u32 length + UTF-8 bytes; `bytes N` =
exactly N bytes; `blob` = everything up to the end of the frame. Times are
`QueryPerformanceCounter` ticks (one clock for both processes).

The engine ends when its input is closed. Standard error is not used.

## Versions

`Hello` and `HelloReply` carry each side's version number. Two sides with different numbers keep
working: a newer version only adds fields at the end of a payload or new message numbers, a field
that is missing reads as its default (the behaviour before it existed), and a message number a side
does not know is ignored. The engine writes a `Log` line saying which side is older, and one per
message number it did not know. What the older side lacks is simply off.

| Version | Added |
|---|---|
| 2 | `Mic`, `MicAudio` |
| 3 | `RegistPsn`, `RegistProgress` |
| 4 | Four more `SessionParams` fields (minimum bitrate, loss report limit, packet priority, keyboard); the console's on-screen keyboard (`KeyboardText`, `KeyboardAccept`, `KeyboardReject`, `KeyboardOpen`, `KeyboardTextChanged`, `KeyboardClosed`); `consoleTargetBitrate` at the end of `Stats`; bitrates up to 100000 kbps |
| 5 | Failures say why: `WakeResult`; the console's MAC at the end of `Wake`; extra search addresses in `DiscoveryStart`; a code (and the console's reason) at the end of a failed `RegistResult` and of `SessionState`. See "Failure codes" |

## Client to engine

| # | Message | Payload | Effect |
|---|---|---|---|
| 1 | Hello | u32 protocolVersion | answered with HelloReply |
| 10 | DiscoveryStart | since version 5 optionally: u32 count, count x str address | consoles on the local network are reported with Hosts. The search goes to 255.255.255.255, to each local subnet's broadcast address, and (version 5) straight to the addresses given, for networks that pass no broadcasts. Sent again while running: the search restarts with the new addresses. The engine rebuilds the search by itself when the PC's networks change |
| 11 | DiscoveryStop | | |
| 12 | Wake | str address, bytes 16 registKey, u8 ps5; since version 5 also bytes 6 mac (zeros = not known) | wakes a console from rest mode: at the address given, at the address Windows' neighbour table has for that MAC, and at each local subnet's broadcast address. Answered with WakeResult (version 5). Send it again every second while waiting |
| 20 | RegistStart | str address, u32 target, bytes 8 accountId, u32 linkCode, u32 consolePin | links with a console; answered with RegistResult |
| 21 | RegistCancel | | also ends a RegistPsn, finished or not |
| 22 | RegistPsn | str psnToken, bytes 32 consoleUid, u8 ps5, bytes 8 accountId | links with a console through PSN: no code and no shared network, the console only has to be signed in to that account with Remote Play enabled. consoleUid is the uid from DevicesResult. Answered with RegistProgress messages and one RegistResult. New in version 3 |
| 30 | ListDevices | u32 requestId, str psnToken | consoles on a PSN account; answered with DevicesResult |
| 31 | NewDeviceUid | u32 requestId | a new client device id for the PSN sign-in; answered with DeviceUid |
| 40 | SessionStart | SessionParams (below) | starts a stream; progress arrives as SessionState |
| 41 | SessionStop | | ends the stream; answered with SessionStopped |
| 42 | Pad | PadState (below) | one controller state; each message is one update to the console |
| 43 | LoginPin | str pin | the console's login PIN, after LoginPinRequest |
| 44 | RequestKeyframe | | asks the console for a fresh picture (after a frame could not be decoded) |
| 45 | Mic | u8 live | 1 opens the microphone (the first time also connects it to the console), 0 mutes it. Only during a stream. New in version 2 |
| 46 | MicAudio | blob: 48 kHz stereo signed 16-bit samples | the microphone's sound, in whole 10 ms frames (480 samples per channel). Dropped while muted. New in version 2 |
| 47 | KeyboardText | str text (UTF-8, at most 4096 bytes) | replaces the text in the console's on-screen keyboard; answered with KeyboardTextChanged. Only between KeyboardOpen and KeyboardClosed, ignored otherwise. New in version 4 |
| 48 | KeyboardAccept | | finishes the entry with the text as it stands (the keyboard's "done"). New in version 4 |
| 49 | KeyboardReject | | closes the console's keyboard without taking the text. New in version 4 |
| 50 | Ping | u64 clientTime, u32 echoBytes | answered with Pong |

**SessionParams**: str host, u8 ps5, bytes 16 registKey, bytes 16 rpKey, bytes 8 accountId,
u32 resolution (360 / 540 / 720 / 1080), u32 fps (30 / 60), u32 bitrateKbps (0 = default, at most
100000), u8 codec (0 H.264, 1 HEVC, 2 HEVC HDR10), u8 dualsense, u8 internet, str psnToken,
bytes 32 deviceUid. With `internet` = 1 the connection goes through PSN (token and deviceUid are
needed, host is not).

Since version 4 four more fields follow, all or none of them: u32 minBitrateKbps, u32
lossReportPermille, u8 priority, u8 keyboard. A request without them behaves as version 3 did
(0, 50, 0, 0).

- **minBitrateKbps**: written as `minBandwidth` into the request that starts the stream (libchiaki
  sends a fixed 0 there). 0 = none. Never above bitrateKbps. Whether a console honours it is not
  known: `consoleTargetBitrate` in `Stats` and the size of the `Video` frames show what it does.
- **lossReportPermille**: five times a second the console is told how many packets arrived and how
  many were lost, and it answers reported loss by lowering the picture quality. This is the most
  loss it is ever told about, in thousandths: 50 = 5 % (the value before version 4), 0 = it is
  always told nothing was lost. With 0 a bad link shows as stutter and broken frames instead of a
  softer picture, because the console keeps sending what the link cannot carry.
- **priority**: what the engine sends to the console during the stream is marked as time-critical
  (DSCP 40 through Windows' qWAVE; the picture itself comes from the console and is not touched).
  Helps on Wi-Fi at most. If Windows will not do it, a `Log` line says so and the stream runs unmarked.
- **keyboard**: the console hands its on-screen keyboard to the client: see "The on-screen keyboard".

**PadState**: u32 buttons, u8 l2, u8 r2, i16 leftX, i16 leftY, i16 rightX, i16 rightY,
2 x (i8 touchId, u16 x, u16 y), u8 hasMotion, f32 gyro[3] (rad/s), f32 accel[3] (g),
u64 motionTimeUs. A touch id of -1 means no finger in that slot; touch coordinates run to
1919 x 1079. Button bits, from bit 0: dpad up, down, left, right, cross, circle, square,
triangle, L1, R1, L3, R3, share, options, touchpad, PS.

## Engine to client

| # | Message | Payload |
|---|---|---|
| 101 | HelloReply | u32 protocolVersion, str engineVersion |
| 102 | Log | u8 level (0 error, 1 warning, 2 info, 3 debug), str text |
| 110 | Hosts | u32 count, then per console: u8 state (0 unknown, 1 on, 2 rest mode), str name, str address, str hostId, str systemVersion, str runningApp, u8 ps5, u32 target |
| 111 | WakeResult | u8 ok, str code, str neighbourAddress (where the neighbour table has the console, "" = not there), u32 unicastSent, u32 broadcastSent, str detail (for the log). New in version 5 |
| 120 | RegistResult | u8 ok, str error; if ok: str nickname, bytes 6 mac, u32 target, bytes 16 registKey, bytes 16 rpKey, u32 rpKeyType, u32 consolePin; if not ok, since version 5: str code, u32 consoleReason (the console's RP-Application-Reason, 0 = none), u32 httpCode |
| 121 | RegistProgress | str text: what RegistPsn is doing right now. New in version 3 |
| 130 | DevicesResult | u32 requestId, str error, u32 count, then per device: str name, bytes 32 uid, u8 ps5, u8 remotePlayEnabled |
| 131 | DeviceUid | u32 requestId, str uid |
| 140 | SessionState | u8 state (1 connecting, 2 streaming, 3 ended), u8 isError, str text; since version 5 also str code (why it ended, "" = no more to say) |
| 141 | Video | u64 engineTime, i32 framesLost, u8 recovered, blob: one complete compressed frame (H.264 / HEVC, Annex B) |
| 142 | AudioFormat | u32 channels, u32 sampleRate |
| 143 | Audio | blob: interleaved signed 16-bit samples |
| 144 | Haptics | blob: 3 kHz stereo signed 16-bit samples for the controller's actuators |
| 145 | Rumble | u8 left, u8 right |
| 146 | TriggerEffects | u8 typeLeft, u8 typeRight, bytes 10 left, bytes 10 right |
| 147 | Intensity | u8 haptics, u8 triggers (0 off, 1 weak, 2 medium, 3 strong) |
| 148 | LoginPinRequest | u8 previousPinWasWrong |
| 149 | Nickname | str name |
| 150 | CantDisplay | u8 on (the console shows content it does not stream) |
| 151 | Stats | u64 packetsReceived, u64 packetsLost (since the last Stats), u32 rttMicroseconds, u64 fecFailures, u64 keyframeRequests (since the start); since version 4 also u32 consoleTargetBitrate: the bitrate the console last said it is aiming for, in the console's own unit (believed kbps), 0 = it has not said yet |
| 152 | SessionStopped | |
| 153 | KeyboardOpen | str text: the console opened its on-screen keyboard; the text is what the field already holds. New in version 4 |
| 154 | KeyboardTextChanged | str text: the text as the console holds it now (its answer to KeyboardText). New in version 4 |
| 155 | KeyboardClosed | the console closed its keyboard. New in version 4 |
| 160 | Pong | u64 clientTime, u64 engineTime, blob: echoBytes zero bytes |

## Failure codes

Since version 5 a failure carries a code next to the engine's own sentence, for the client's own words.
The sentence stays for the log and for older clients.

**WakeResult.code**: "" sent; `bad-key` the stored registration key is not 8 hex digits (link again);
`no-target` no address and no network adapter to send to; `send-failed` nothing could be sent.

**RegistResult.code**: `no-answer` no answer to the search (it is sent every 500 ms for 3 s);
`search-failed` the search could not be sent; `connect-failed` it answered but took no connection for
the request; `no-response` the request went out and no answer came; `refused` the console said no, with
`consoleReason` (0x80108b09 wrong code, 0x80108b02 PSN account unknown to it, 0x80108b10 in use,
0x80108b11 needs an update, 0x80108b15 Remote Play crashed) and `httpCode`; `bad-response`; through PSN:
`psn-connection` the direct connection broke during the exchange, `psn-timeout` reached but it handed
over no keys within 20 s, or an internet code (below) when it was not reached; `cancelled`; `bad-request`.

**SessionState.code** (ended): `in-use`, `refused`, `crash`, `version` (the console's session answer);
`psn-regist` (optionally `:<RP-Application-Reason in hex>`) / `psn-timeout` internet play, the console's
keys did not come through PSN; `disconnected` the stream stopped arriving; `ctrl` the control
connection failed; `internet:<step>:<error>` internet play stopped at a step: `upnp`, `psn-session`,
`offer`, `console-start`, `punch`, `session-start`, with `timeout`, `http`, `unreachable`, `refused`,
`canceled`, `network` or `other`.

## Developer checks

- `nixani-engine.exe --selftest`: the parts of linking, waking and internet play that can be checked
  without a console (a "would block" receive is waited out, private STUN answers are skipped, where a
  wake goes, the failure codes). Sockets on 127.0.0.1 only. Its exit code is the number of failures.
- `NXE_NET_SANDBOX=1` in the engine's environment: every discovery, wake and link packet stays on this
  PC (127.0.0.0/8; anything else, broadcasts and PSN are refused), so a client can be tried against a
  stand-in console without touching the network.

## A stream, step by step

1. `Hello`, wait for `HelloReply`.
2. `DiscoveryStart`; pick a console from `Hosts`. If it is in rest mode, `Wake` it and wait until
   `Hosts` shows it on.
3. Once per console: `RegistStart` with the 8-digit code the console shows; keep the keys from
   `RegistResult`. Or, without the code: `ListDevices`, then `RegistPsn` with that console's uid.
4. `SessionStart`. `SessionState` reports connecting, then streaming. From then on `Video`,
   `Audio` and the feedback messages arrive, and every `Pad` message is sent to the console.
5. `SessionStop`, wait for `SessionStopped`. A session that ended by itself (`SessionState` 3)
   is stopped the same way before the next one starts.

A microphone is optional: once the stream runs, `Mic` 1 opens it and `MicAudio` carries its sound
(48 kHz, stereo, 16-bit, 10 ms at a time); the engine encodes it and sends it to the console, where
it is the player's voice in party and game chat. `Mic` 0 mutes it.

## The on-screen keyboard

With `keyboard` = 1 in `SessionParams` the console is told at the start of the stream that the
client has a keyboard. When a text field is opened on the console, `KeyboardOpen` arrives with the
text already in the field. The client then sends the whole text each time it changes
(`KeyboardText`); the console answers each one with `KeyboardTextChanged`, carrying the text as it
now holds it (it may have cut or changed it). `KeyboardAccept` finishes the entry, `KeyboardReject`
abandons it, and `KeyboardClosed` arrives when the console closes the keyboard, whoever closed it.
With `keyboard` = 0 nothing of this happens and the console shows its own keyboard as always.

The engine decodes no video and opens no audio device or controller: that is the client's part.
