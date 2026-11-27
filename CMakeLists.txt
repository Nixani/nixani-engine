cmake_minimum_required(VERSION 3.25)

project(nixani-engine VERSION 1.3.1 LANGUAGES C CXX)

set(CMAKE_CXX_STANDARD 20)
set(CMAKE_CXX_STANDARD_REQUIRED ON)
set(CMAKE_CXX_EXTENSIONS OFF)

if(NOT WIN32)
	message(FATAL_ERROR "nixani-engine currently builds for Windows only.")
endif()

# ---------------------------------------------------------------------------
# libchiaki (chiaki-ng): the Remote Play protocol. Its GUI, CLI and decoders are
# not built; the engine only passes the stream on.
# ---------------------------------------------------------------------------
set(CHIAKI_ENABLE_TESTS OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_CLI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_GUI OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_STEAM_SHORTCUT OFF CACHE BOOL "" FORCE)
set(CHIAKI_ENABLE_SETSU OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_STEAMDECK_NATIVE OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_FFMPEG_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_PI_DECODER OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_SPEEX OFF CACHE STRING "" FORCE)
set(CHIAKI_ENABLE_RUDP ON CACHE STRING "" FORCE)

# Code generation: protoc from grpcio-tools (see tools/protoc.cmd) + the nanopb generator, both via .venv.
set(NXE_VENV_PYTHON "${CMAKE_CURRENT_SOURCE_DIR}/.venv/Scripts/python.exe")
if(NOT EXISTS "${NXE_VENV_PYTHON}")
	message(FATAL_ERROR "Python venv missing. Run .\\setup.ps1 (or: python -m venv .venv && .venv\\Scripts\\pip install protobuf grpcio-tools)")
endif()
set(PROTOC "${CMAKE_CURRENT_SOURCE_DIR}/tools/protoc.cmd" CACHE FILEPATH "" FORCE)
set(PYTHON_EXECUTABLE "${NXE_VENV_PYTHON}" CACHE FILEPATH "" FORCE)
set(Python_EXECUTABLE "${NXE_VENV_PYTHON}" CACHE FILEPATH "" FORCE)
set(nanopb_BUILD_GENERATOR OFF CACHE BOOL "" FORCE)
set(nanopb_MSVC_STATIC_RUNTIME OFF CACHE BOOL "" FORCE)

add_subdirectory(third_party/chiaki-ng EXCLUDE_FROM_ALL)

# Changes to libchiaki, kept here because chiaki-ng is an unmodified submodule. Each one swaps a piece
# of text in one source file; the changed copy is compiled in place of the original. A piece of text
# that is no longer there stops the configure step, so an updated chiaki-ng cannot drop a change unseen.
#   nxe_patch_chiaki(<file under lib/src> <old text> <new text> [<old text> <new text> ...])
get_target_property(NXE_CHIAKI_SOURCES chiaki-lib SOURCES)
function(nxe_patch_chiaki file)
	set(path "${CMAKE_CURRENT_SOURCE_DIR}/third_party/chiaki-ng/lib/src/${file}")
	file(READ "${path}" text)
	math(EXPR last "${ARGC} - 1")
	foreach(i RANGE 1 ${last} 2) # ARGV<n>, not a list: the texts contain semicolons
		math(EXPR j "${i} + 1")
		set(old "${ARGV${i}}")
		set(new "${ARGV${j}}")
		string(FIND "${text}" "${old}" at)
		if(at EQUAL -1)
			message(FATAL_ERROR "${file} in chiaki-ng no longer has the text a change replaces (\"${old}\"): check whether the change is still needed.")
		endif()
		string(REPLACE "${old}" "${new}" text "${text}")
	endforeach()
	file(CONFIGURE OUTPUT "${CMAKE_CURRENT_BINARY_DIR}/chiaki-fixes/${file}" CONTENT "${text}" @ONLY) # rewritten only when it changes
	string(REPLACE "." "\\." pattern "${file}")
	list(FILTER NXE_CHIAKI_SOURCES EXCLUDE REGEX "(^|/)src/${pattern}$")
	list(APPEND NXE_CHIAKI_SOURCES "${CMAKE_CURRENT_BINARY_DIR}/chiaki-fixes/${file}")
	set(NXE_CHIAKI_SOURCES "${NXE_CHIAKI_SOURCES}" PARENT_SCOPE)
endfunction()

# A fix: packetstats.c works out how many audio packets went missing as "newest 16-bit frame number
# minus oldest". C does that subtraction in int, so each time the frame number wraps around (every
# 65536 audio frames = 10 min 55 s of streaming) the result is a huge number instead of a small one,
# and the console is told once that about three quarters of all packets were lost. Doing the
# subtraction in 16 bits gives what the code's own comment asks for.
nxe_patch_chiaki(packetstats.c
	"uint64_t seq_diff = stats->seq_max - stats->seq_min;" "uint64_t seq_diff = (uint16_t)(stats->seq_max - stats->seq_min);")

# The minimum bitrate (SessionParams.minBitrateKbps): the request that starts a stream carries
# "minBandwidth", which libchiaki sends as a fixed 0. The number now comes from a variable the engine
# sets before it starts a session (0 unless the client asks for more).
nxe_patch_chiaki(launchspec.c
	"static const char launchspec_fmt[] =" "unsigned int nxe_min_bandwidth_kbps = 0;\n\nstatic const char launchspec_fmt[] ="
	"\\\"minBandwidth\\\":0," "\\\"minBandwidth\\\":%u,"
	"launch_spec->bw_kbps_sent, launch_spec->mtu, launch_spec->rtt," "launch_spec->bw_kbps_sent, launch_spec->mtu, launch_spec->rtt, nxe_min_bandwidth_kbps,")

# The console's own target bitrate (Stats.consoleTargetBitrate): the console reports it in its
# connection quality messages, which libchiaki only writes to its most detailed log. The last value is
# kept in a variable the engine reads.
nxe_patch_chiaki(streamconnection.c
	"#define STREAM_CONNECTION_PORT 9296" "unsigned int nxe_console_target_bitrate = 0;\n\n#define STREAM_CONNECTION_PORT 9296"
	"tkproto_ConnectionQualityPayload q = msg.connection_quality_payload;" "tkproto_ConnectionQualityPayload q = msg.connection_quality_payload;\n\t\tif(q.has_target_bitrate)\n\t\t\tnxe_console_target_bitrate = q.target_bitrate;"
	# Each trigger effects packet's header bytes (0, 3, 4: libchiaki leaves them out of its event) in the log: they may say
	# which trigger a packet is for, which decides whether a "00" for the other trigger means "off" or "leave it".
	"event.type = CHIAKI_EVENT_TRIGGER_EFFECTS;" "CHIAKI_LOGI(stream_connection->log, \"Trigger effects packet: %zu bytes, header %02x %02x %02x %02x %02x\", buf_size, buf[0], buf[1], buf[2], buf[3], buf[4]);
	event.type = CHIAKI_EVENT_TRIGGER_EFFECTS;")

# A fix for the on-screen keyboard messages (used since SessionParams.keyboard exists): ctrl.c trusts
# the text length a message names and only checks it with assert(), which a release build leaves out.
# A message that names more text than it carries is now dropped instead of read past its end.
nxe_patch_chiaki(ctrl.c
	"assert(payload_size == sizeof(CtrlKeyboardOpenMessage) + msg->text_length);"
	"if(msg->text_length > payload_size - sizeof(CtrlKeyboardOpenMessage))\n\t{\n\t\tCHIAKI_LOGE(ctrl->session->log, \"Ctrl received keyboard open with a text length beyond the message\");\n\t\treturn;\n\t}"
	"assert(payload_size == sizeof(CtrlKeyboardTextResponseMessage) + msg->text_length1);"
	"if(msg->text_length1 > payload_size - sizeof(CtrlKeyboardTextResponseMessage))\n\t{\n\t\tCHIAKI_LOGE(ctrl->session->log, \"Ctrl received keyboard text with a text length beyond the message\");\n\t\treturn;\n\t}")

# A fix (the same as upstream chiaki-ng PR #899): on Windows a socket can be reported readable with
# nothing to read (WSAEventSelect, which libchiaki waits with, may signal FD_READ early; Microsoft says
# programs must expect it). The stream (takion.c) and the PSN connection (rudp.c) took the
# "would block" answer as a broken connection: a PSN link from another home could fail at the cookie
# step ("Rudp recv failed: 10035"), and a stream could end at its start ("Takion recv failed: 10035").
# They now wait again. nxe_spurious_wakeups counts how often it happened (the engine logs it at the end
# of a session); nxe_inject_wouldblock lets the engine's --selftest fake such an answer.
set(NXE_RECV_HELPERS "static CHIAKI_SSIZET_TYPE nxe_recv(chiaki_socket_t sock, void *buf, size_t len)\n{\n\tif(nxe_inject_wouldblock > 0)\n\t{\n\t\tnxe_inject_wouldblock--;\n#ifdef _WIN32\n\t\tWSASetLastError(WSAEWOULDBLOCK);\n#else\n\t\terrno = EWOULDBLOCK;\n#endif\n\t\treturn -1;\n\t}\n\treturn recv(sock, (CHIAKI_SOCKET_BUF_TYPE)buf, len, 0);\n}\n\nstatic bool nxe_would_block(void)\n{\n#ifdef _WIN32\n\treturn WSAGetLastError() == WSAEWOULDBLOCK;\n#else\n\treturn errno == EAGAIN || errno == EWOULDBLOCK;\n#endif\n}\n")
# A fix in the same file: the stream's socket asked Windows for a receive buffer of only 100 KB (the
# window it names to the console). The console sends each video frame as one burst at the wire's speed;
# a 30 fps frame at 30 Mbps (110-140 packets, 160-200 KB) does not fit in 100 KB, and at 60 fps two
# frames do not, so whenever the receive thread was a few milliseconds late (the PC busy for a moment)
# Windows threw the rest of the burst away: "Frame Processor received 81 / 103 units", FEC failed, a
# corrupt picture and a wait for a new key frame (the 100-300 ms freezes). The socket now asks for 4 MB
# (over half a second at 50 Mbps); the window named to the console stays as it was.
nxe_patch_chiaki(takion.c
	"static ChiakiErrorCode takion_recv(ChiakiTakion *takion, uint8_t *buf, size_t *buf_size, uint64_t timeout_ms);"
	"unsigned long nxe_spurious_wakeups = 0;\nint nxe_inject_wouldblock = 0;\n${NXE_RECV_HELPERS}\nstatic int nxe_takion_rcvbuf(ChiakiTakion *takion)\n{\n\tint want = 4 * 1024 * 1024;\n\tsetsockopt(takion->sock, SOL_SOCKET, SO_RCVBUF, (const CHIAKI_SOCKET_BUF_TYPE)&want, sizeof(want));\n\tint got = 0;\n\tsocklen_t got_len = sizeof(got);\n\tif(getsockopt(takion->sock, SOL_SOCKET, SO_RCVBUF, (CHIAKI_SOCKET_BUF_TYPE)&got, &got_len) == 0 && got > 0)\n\t{\n\t\tCHIAKI_LOGI(takion->log, \"Takion receive buffer %d KB\", got / 1024);\n\t\treturn got;\n\t}\n\treturn want;\n}\n\nstatic ChiakiErrorCode takion_recv(ChiakiTakion *takion, uint8_t *buf, size_t *buf_size, uint64_t timeout_ms);"
	"const int rcvbuf_val = takion->a_rwnd;"
	"const int rcvbuf_val = nxe_takion_rcvbuf(takion);"
	"\tCHIAKI_SSIZET_TYPE received_sz = recv(takion->sock, buf, *buf_size, 0);"
	"\tCHIAKI_SSIZET_TYPE received_sz = nxe_recv(takion->sock, buf, *buf_size);\n\tfor(int nxe_tries = 0; received_sz < 0 && nxe_would_block() && nxe_tries < 1000; nxe_tries++)\n\t{\n\t\tnxe_spurious_wakeups++;\n\t\tChiakiErrorCode nxe_err = chiaki_stop_pipe_select_single(&takion->stop_pipe, takion->sock, false, timeout_ms);\n\t\tif(nxe_err != CHIAKI_ERR_SUCCESS)\n\t\t\treturn nxe_err;\n\t\treceived_sz = nxe_recv(takion->sock, buf, *buf_size);\n\t}")
nxe_patch_chiaki(remote/rudp.c
	"#define RUDP_EXPECT_TIMEOUT_MS 1000"
	"#define RUDP_EXPECT_TIMEOUT_MS 1000\n#include <errno.h>\nextern unsigned long nxe_spurious_wakeups;\nextern int nxe_inject_wouldblock;\n${NXE_RECV_HELPERS}"
	"\tCHIAKI_SSIZET_TYPE received_sz = recv(rudp->sock, (CHIAKI_SOCKET_BUF_TYPE) buf, buf_size, 0);"
	"\tCHIAKI_SSIZET_TYPE received_sz = nxe_recv(rudp->sock, buf, buf_size);\n\tfor(int nxe_tries = 0; received_sz < 0 && nxe_would_block() && nxe_tries < 1000; nxe_tries++)\n\t{\n\t\tnxe_spurious_wakeups++;\n\t\tChiakiErrorCode nxe_err = chiaki_stop_pipe_select_single(&rudp->stop_pipe, rudp->sock, false, RUDP_EXPECT_TIMEOUT_MS);\n\t\tif(nxe_err != CHIAKI_ERR_SUCCESS)\n\t\t\treturn nxe_err;\n\t\treceived_sz = nxe_recv(rudp->sock, buf, buf_size);\n\t}")

# A fix: the console's keys arrive inside a session when linking through PSN (and before every stream
# over the internet). libchiaki waited 10 s for them and then, whether they came, the exchange failed or
# the time ran out, reported "Stopped" (and "Console auto registered successfully" in the log). A
# failure now ends as CHIAKI_QUIT_REASON_PSN_REGIST_FAILED, a timeout too (after 20 s: a console that
# has just woken up can be slow), with nxe_psn_regist_timed_out telling the two apart. A second fix there:
# the session thread waited for the key exchange's thread to finish while holding the state lock that
# the exchange's callback takes, so an exchange still running when the wait ran out (it is not
# interrupted by the stop) hung the session for good and the client heard nothing. The lock is now let go
# while it waits; keys that arrive late still count.
nxe_patch_chiaki(session.c
	"static bool session_check_state_pred_regist(void *user)"
	"int nxe_psn_regist_timed_out = 0;\n\nstatic bool session_check_state_pred_regist(void *user)"
	"10000, session_check_state_pred_regist, session);"
	"20000, session_check_state_pred_regist, session);\n\t\tconst bool nxe_wait_expired = !session_check_state_pred_regist(session);\n\t\tconst bool nxe_stopping = session->should_stop;\n\t\tchiaki_mutex_unlock(&session->state_mutex);"
	"chiaki_regist_fini(&regist);"
	"chiaki_regist_fini(&regist);\n\t\tchiaki_mutex_lock(&session->state_mutex);\n\t\tnxe_psn_regist_timed_out = 0;\n\t\tif(!session->psn_regist_succeeded && !nxe_stopping)\n\t\t{\n\t\t\tif(nxe_wait_expired)\n\t\t\t{\n\t\t\t\tCHIAKI_LOGE(session->log, \"PSN link: handshake ok, the console did not send its keys within 20 s\");\n\t\t\t\tsession->quit_reason = CHIAKI_QUIT_REASON_PSN_REGIST_FAILED;\n\t\t\t\tnxe_psn_regist_timed_out = 1;\n\t\t\t\tQUIT(quit);\n\t\t\t}\n\t\t\tif(session->quit_reason == CHIAKI_QUIT_REASON_PSN_REGIST_FAILED)\n\t\t\t\tQUIT(quit);\n\t\t}")

# Linking with the code (regist.c):
# - Why it failed, for the client: the step (nxe_regist_stage), the console's HTTP answer and its
#   RP-Application-Reason (wrong code, unknown PSN account, in use, needs an update), which libchiaki
#   only wrote to the log.
# - The search packet (SRC3 / SRC2) is sent again every 500 ms within the 3 s wait instead of once, and
#   a "port unreachable" answer (WSAECONNRESET on Windows) no longer ends the search at once.
# - Socket errors are logged with WSAGetLastError(); strerror(errno) says nothing on Windows.
# Stages: 1 no answer to the search, 2 the search could not be sent, 3 no connection for the request,
# 4 no answer to the request, 5 the console refused (HTTP code + reason), 6 / 7 the PSN connection
# (rudp init / cookie), 8 an unreadable answer.
nxe_patch_chiaki(regist.c
	"static void *regist_thread_func(void *user);"
	"int nxe_regist_stage = 0;\nunsigned int nxe_regist_http = 0;\nunsigned int nxe_regist_reason = 0;\nint nxe_regist_search_sent = 0;\nint nxe_regist_last_wsa = 0;\n\nstatic void *regist_thread_func(void *user);"
	"chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_REGIST);"
	"chiaki_thread_set_affinity(CHIAKI_THREAD_NAME_REGIST);\n\tnxe_regist_stage = 0;\n\tnxe_regist_http = 0;\n\tnxe_regist_reason = 0;\n\tnxe_regist_search_sent = 0;\n\tnxe_regist_last_wsa = 0;"
	"CHIAKI_LOGE(regist->log, \"Regist received HTTP code %d\", http_response.code);"
	"nxe_regist_stage = 5;\n\t\tnxe_regist_http = (unsigned int)http_response.code;\n\t\tCHIAKI_LOGE(regist->log, \"Regist received HTTP code %d\", http_response.code);"
	"uint32_t reason = strtoul(header->value, NULL, 0x10);"
	"uint32_t reason = strtoul(header->value, NULL, 0x10);\n\t\t\t\tnxe_regist_reason = reason;"
	"r = send(sock, src, strlen(src) + 1, 0);"
	"r = send(sock, src, strlen(src) + 1, 0);\n\tif(r >= 0)\n\t\tnxe_regist_search_sent++;"
	"err = chiaki_stop_pipe_select_single(&regist->stop_pipe, sock, false, timeout_abs_ms - now_ms);"
	"{\n\t\t\tuint64_t nxe_slice = timeout_abs_ms - now_ms;\n\t\t\tif(nxe_slice > 500)\n\t\t\t\tnxe_slice = 500;\n\t\t\terr = chiaki_stop_pipe_select_single(&regist->stop_pipe, sock, false, nxe_slice);\n\t\t\tif(err == CHIAKI_ERR_TIMEOUT && chiaki_time_now_monotonic_ms() + 50 < timeout_abs_ms)\n\t\t\t{\n\t\t\t\tint nxe_r = regist->info.broadcast ? sendto_broadcast(regist->log, sock, src, strlen(src) + 1, 0, (struct sockaddr *)&send_addr, send_addr_len) : send(sock, src, strlen(src) + 1, 0);\n\t\t\t\tif(nxe_r < 0)\n\t\t\t\t\tnxe_regist_last_wsa = WSAGetLastError();\n\t\t\t\telse\n\t\t\t\t\tnxe_regist_search_sent++;\n\t\t\t\tcontinue;\n\t\t\t}\n\t\t}"
	"CHIAKI_LOGE(regist->log, \"Regist timed out waiting for search response\");"
	"{\n\t\t\t\tnxe_regist_stage = 1;\n\t\t\t\tCHIAKI_LOGE(regist->log, \"Regist timed out waiting for search response (%d search packets sent, last socket error %d)\", nxe_regist_search_sent, nxe_regist_last_wsa);\n\t\t\t}"
	"CHIAKI_LOGE(regist->log, \"Regist failed to receive search response: %s\", strerror(errno));"
	"{\n\t\t\t\tnxe_regist_last_wsa = WSAGetLastError();\n\t\t\t\tif(nxe_regist_last_wsa == WSAECONNRESET || nxe_regist_last_wsa == WSAEWOULDBLOCK)\n\t\t\t\t\tcontinue;\n\t\t\t\tCHIAKI_LOGE(regist->log, \"Regist failed to receive search response: socket error %d\", nxe_regist_last_wsa);\n\t\t\t}"
	"CHIAKI_LOGE(regist->log, \"Regist failed to send search: %s\", strerror(errno));"
	"nxe_regist_stage = 2;\n\t\tnxe_regist_last_wsa = WSAGetLastError();\n\t\tCHIAKI_LOGE(regist->log, \"Regist failed to send search: socket error %d\", nxe_regist_last_wsa);"
	"CHIAKI_LOGE(regist->log, \"Regist eventually failed to connect for search\");"
	"nxe_regist_stage = 2;\n\t\tCHIAKI_LOGE(regist->log, \"Regist eventually failed to connect for search\");"
	"CHIAKI_LOGE(regist->log, \"REGIST - Failed to init rudp\");"
	"nxe_regist_stage = 6;\n\t\t\tCHIAKI_LOGE(regist->log, \"REGIST - Failed to init rudp\");"
	"CHIAKI_LOGE(regist->log, \"REGIST - Failed to pass rudp cookie\");"
	"nxe_regist_stage = 7;\n\t\t\tCHIAKI_LOGE(regist->log, \"REGIST - Failed to pass rudp cookie\");"
	"CHIAKI_LOGE(regist->log, \"Regist eventually failed to connect for request\");"
	"{\n\t\t\t\tnxe_regist_stage = 3;\n\t\t\t\tCHIAKI_LOGE(regist->log, \"Regist eventually failed to connect for request\");\n\t\t\t}"
	"CHIAKI_LOGE(regist->log, \"Regist failed to receive response HTTP header\");"
	"if(!nxe_regist_stage)\n\t\t\tnxe_regist_stage = 4;\n\t\tCHIAKI_LOGE(regist->log, \"Regist failed to receive response HTTP header\");"
	"CHIAKI_LOGE(regist->log, \"Regist search failed\");"
	"{\n\t\t\t\tif(!nxe_regist_stage)\n\t\t\t\t\tnxe_regist_stage = 2;\n\t\t\t\tCHIAKI_LOGE(regist->log, \"Regist search failed\");\n\t\t\t}"
	"CHIAKI_LOGE(regist->log, \"Regist eventually failed\");"
	"{\n\t\t\tif(!nxe_regist_stage)\n\t\t\t\tnxe_regist_stage = 8;\n\t\t\tCHIAKI_LOGE(regist->log, \"Regist eventually failed\");\n\t\t}")

# Internet play (holepunch.c, stun.h):
# - A STUN server that answers with a private address (10/8, 172.16/12, 192.168/16, 100.64/10, ...)
#   is not telling this network's internet address: such an answer is skipped and the next server
#   asked (upstream chiaki-ng #891). nxe_stun_address_is_private is also what --selftest checks.
# - NOT changed (reverted 27 Nov 2026): holepunch.c's test whether a "derived" candidate is a local address
#   compares one character too many, so it never matches, and every internet stream sends the console the
#   remote candidate's address. Engine 1.3.0 "fixed" the comparison; behind a double or carrier-grade NAT the
#   console was then told this PC's private address for the stream: the handshake answered, every stream
#   packet after it went unanswered ("StreamConnection didn't receive bang"), while 1.2.0 worked. Upstream
#   chiaki-ng's behaviour is what internet play is known to work with: keep it.
nxe_patch_chiaki(remote/stun.h
	"static bool stun_get_external_address_from_server(ChiakiLog *log, StunServer *server, char *address, uint16_t *port, chiaki_socket_t *sock, bool ipv4);"
	"static bool stun_get_external_address_from_server(ChiakiLog *log, StunServer *server, char *address, uint16_t *port, chiaki_socket_t *sock, bool ipv4);\n\nint nxe_stun_address_is_private(const char *address)\n{\n    unsigned int a = 0, b = 0, c = 0, d = 0;\n    if(!address || sscanf(address, \"%u.%u.%u.%u\", &a, &b, &c, &d) != 4)\n        return 0;\n    return a == 0 || a == 10 || a == 127 || (a == 100 && b >= 64 && b <= 127) || (a == 169 && b == 254) || (a == 172 && b >= 16 && b <= 31) || (a == 192 && b == 168);\n}"
	"inet_ntop(AF_INET, &addr, address, INET_ADDRSTRLEN);"
	"inet_ntop(AF_INET, &addr, address, INET_ADDRSTRLEN);\n                if(nxe_stun_address_is_private(address))\n                {\n                    CHIAKI_LOGW(log, \"remote/stun.h: STUN server %s:%d answered with a private address (%s), not this network's internet address: skipped\", server->host, server->port, address);\n                    return false;\n                }")
nxe_patch_chiaki(remote/holepunch.c
	# The session's state lock was left locked on every way out of "create the PSN session" and "wait for the console"
	# but the good one: a cancel, an answer without the expected fields, an unexpected notification. The thread then
	# ended holding it, and the clean-up (chiaki_holepunch_session_fini, on the command thread) waited for it for
	# good: the engine stopped answering until the app was started again. Each of these now unlocks first.
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: JSON does not contain member with online Id of user\");"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: JSON does not contain member with online Id of user\"); chiaki_mutex_unlock(&session->state_mutex);"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: could not extra PSN online id string.\");"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: could not extra PSN online id string.\"); chiaki_mutex_unlock(&session->state_mutex);"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: could not allocate space for PSN online id string.\");"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: could not allocate space for PSN online id string.\"); chiaki_mutex_unlock(&session->state_mutex);"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: Got unexpected notification of type %d\", notif->type);"
	"CHIAKI_LOGE(session->log, \"chiaki_holepunch_session_create: Got unexpected notification of type %d\", notif->type); chiaki_mutex_unlock(&session->state_mutex);"
	# (The cancel inside each loop only: the ones before the loops do not hold the lock.)
	"            CHIAKI_LOGI(session->log, \"chiaki_holepunch_session_create: canceled\");\n            err = CHIAKI_ERR_CANCELED;\n            return err;\n        }\n        chiaki_mutex_unlock(&session->stop_mutex);\n        http_check_session(session, true);"
	"            CHIAKI_LOGI(session->log, \"chiaki_holepunch_session_create: canceled\");\n            chiaki_mutex_unlock(&session->state_mutex);\n            err = CHIAKI_ERR_CANCELED;\n            return err;\n        }\n        chiaki_mutex_unlock(&session->stop_mutex);\n        http_check_session(session, true);"
	"            CHIAKI_LOGI(session->log, \"chiaki_holepunch_session_start: canceled\");\n            err = CHIAKI_ERR_CANCELED;\n            return err;\n        }\n        chiaki_mutex_unlock(&session->stop_mutex);\n        http_check_session(session, false);"
	"            CHIAKI_LOGI(session->log, \"chiaki_holepunch_session_start: canceled\");\n            chiaki_mutex_unlock(&session->state_mutex);\n            err = CHIAKI_ERR_CANCELED;\n            return err;\n        }\n        chiaki_mutex_unlock(&session->stop_mutex);\n        http_check_session(session, false);"
	# ... and "wait for the console" unlocked once too often when all went well (after its loop, which had unlocked
	# already): on Windows that can make the next thread to take the lock wait for good. After the loop it is now
	# only unlocked when the loop was left early, which is when it is still locked.
	"        log_session_state(session);\n        chiaki_mutex_unlock(&session->state_mutex);\n    }\n    chiaki_mutex_unlock(&session->state_mutex);\n    return err;"
	"        log_session_state(session);\n        chiaki_mutex_unlock(&session->state_mutex);\n    }\n    if(!finished)\n        chiaki_mutex_unlock(&session->state_mutex);\n    return err;")

# Discovery: the "extra" addresses (each subnet's broadcast address, and since protocol 5 the last known
# address of each linked console, for networks that do not pass broadcasts) were only searched when
# the main search went to 255.255.255.255. They are now always searched, so a test run can aim the main
# search at this PC alone. Socket errors are logged with their Windows number.
# A fix: the search's receive thread ended for good on the first failed read, and on Windows a read
# fails for harmless reasons: "would block" after an early FD_READ (as in takion.c above), and
# WSAECONNRESET when a search packet earlier met a closed port somewhere (Windows reports the ICMP
# "port unreachable" on the next read of a UDP socket). Discovery then found nothing more until the app
# restarted ("Discovery thread failed to read from socket" in the log), and a console in rest mode could
# not be seen or woken. Those reads are now skipped, and the socket is told not to report ICMP errors.
nxe_patch_chiaki(discoveryservice.c
	"bool send_extra_broadcast = false;" "bool send_extra_broadcast = true;")
nxe_patch_chiaki(discovery.c
	"CHIAKI_LOGE(discovery->log, \"Discovery failed to send: %s\", strerror(errno));"
	"CHIAKI_LOGE(discovery->log, \"Discovery failed to send: socket error %d\", WSAGetLastError());"
	"CHIAKI_LOGE(discovery->log, \"Discovery failed to setsockopt SO_BROADCAST\");"
	"CHIAKI_LOGE(discovery->log, \"Discovery failed to setsockopt SO_BROADCAST\");\n#ifdef _WIN32\n\t{\n\t\tBOOL nxe_report = FALSE;\n\t\tDWORD nxe_bytes = 0;\n\t\tWSAIoctl(discovery->socket, _WSAIOW(IOC_VENDOR, 12) /* SIO_UDP_CONNRESET */, &nxe_report, sizeof(nxe_report), NULL, 0, &nxe_bytes, NULL, NULL);\n\t}\n#endif"
	"CHIAKI_LOGE(discovery->log, \"Discovery thread failed to read from socket\");"
	"{\n\t\t\t\tint nxe_e = WSAGetLastError();\n\t\t\t\tif(nxe_e == WSAEWOULDBLOCK || nxe_e == WSAECONNRESET || nxe_e == WSAEMSGSIZE)\n\t\t\t\t\tcontinue;\n\t\t\t\tCHIAKI_LOGE(discovery->log, \"Discovery thread failed to read from socket: socket error %d\", nxe_e);\n\t\t\t}")

set_target_properties(chiaki-lib PROPERTIES SOURCES "${NXE_CHIAKI_SOURCES}")
# The changed copies live in the build folder and include headers that sit next to the originals
# (remote/holepunch.c includes "../aia.h" and "../utils.h", which resolve against src/remote).
target_include_directories(chiaki-lib PRIVATE "${CMAKE_CURRENT_SOURCE_DIR}/third_party/chiaki-ng/lib/src"
	"${CMAKE_CURRENT_SOURCE_DIR}/third_party/chiaki-ng/lib/src/remote")

# gf-complete calls __cpuidex without including <intrin.h>; clang 16+ rejects the implicit declaration.
target_compile_options(gf_complete PRIVATE /FIintrin.h)

# chiaki-lib passes -Wall, which clang-cl treats as -Weverything. Keep its warnings out of the log.
foreach(tgt chiaki-lib gf_complete jerasure protobuf-nanopb-static libcurl_object)
	if(TARGET ${tgt})
		target_compile_options(${tgt} PRIVATE -w)
	endif()
endforeach()

# ---------------------------------------------------------------------------
# The engine
# ---------------------------------------------------------------------------
add_executable(nixani-engine src/main.cpp protocol/nxe_protocol.h)
target_compile_definitions(nixani-engine PRIVATE NOMINMAX WIN32_LEAN_AND_MEAN NXE_VERSION="${PROJECT_VERSION}")
target_compile_options(nixani-engine PRIVATE /W4 /utf-8)
target_link_libraries(nixani-engine PRIVATE chiaki-lib ws2_32 iphlpapi avrt)
