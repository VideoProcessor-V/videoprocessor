// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// SW-CONFIGGUI item 11 (owner decision Q7): VP-V's RPC sidecar (src/VP-V/gui/VpvRpcSidecarServer.cpp) listened on
// INADDR_ANY and admitted every private-range peer (10/8, 172.16/12, 192.168/16, 169.254/16), so any machine on the
// LAN could drive ProjectorTest / Calibration. The owner's requirement: LOOPBACK ONLY by default; a LAN peer is
// accepted only with [vpv] rpc_sidecar_allow_lan on. The contract (swc-configgui-spec.md item 11) is the header-only
// policy src/VP-V/gui/VpvRpcSidecarPolicy.h, namespace VpvSidecarRpc:
//   kAllowLanSection = "vpv", kAllowLanKey = "rpc_sidecar_allow_lan", kAllowLanDefault = false,
//   BindAddressHostOrder(allowLan) -> INADDR_LOOPBACK / INADDR_ANY, AcceptPeer(peer, allowLan) -> 127/8 or allowLan.
// The header does not exist on the base (e25669215): every test here fails there to compile, by design (red).
#include "pch.h"

#include <winsock2.h>
#include <ws2tcpip.h>
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <RendererProfileConfig.h>
#include <VP-V/gui/VpvRpcSidecarPolicy.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <ConfigurationRpcProtocol.h>
#include <VP-V/gui/VpvProjectorTestGate.h>
#include <VP-V/modules/control/config/TargetShaderPolicy.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvSidecarRpcWire.h>
#include <VP-V/modules/control/config/editor/VpvRpcClient.h>
#include <array>
#include <chrono>
#include <condition_variable>
#include <functional>
#include <memory>
#include <mutex>
#include <thread>
#include <vector>

#include <algorithm>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <iterator>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VpvRpcSidecarPolicyTest
{
	namespace
	{
		// The real-socket waits: a local connect completes or is refused within milliseconds; 3 s only bounds a
		// stalled stack (it never decides an outcome by itself: a timeout counts as "not connected").
		constexpr long kConnectWaitMicroseconds = 3000000;

		sockaddr_in Peer(unsigned a, unsigned b, unsigned c, unsigned d)
		{
			sockaddr_in peer{};
			peer.sin_family = AF_INET;
			peer.sin_addr.s_addr = htonl((a << 24) | (b << 16) | (c << 8) | d);
			peer.sin_port = htons(50000);
			return peer;
		}

		std::wstring Dotted(unsigned long hostOrder)
		{
			return std::to_wstring((hostOrder >> 24) & 0xFF) + L"." + std::to_wstring((hostOrder >> 16) & 0xFF) + L"." +
				std::to_wstring((hostOrder >> 8) & 0xFF) + L"." + std::to_wstring(hostOrder & 0xFF);
		}

		// The base server's own peer rule (VpvRpcSidecarServer.cpp PrivatePeer at e25669215), copied as the production
		// negative control: it admits the LAN peers the new default must refuse.
		bool BasePrivatePeer(const sockaddr_in& peer)
		{
			const uint32_t address = ntohl(peer.sin_addr.s_addr);
			const uint8_t first = static_cast<uint8_t>(address >> 24);
			const uint8_t second = static_cast<uint8_t>(address >> 16);
			return first == 127 || first == 10 || (first == 172 && second >= 16 && second <= 31) ||
				(first == 192 && second == 168) || (first == 169 && second == 254);
		}

		struct WinsockScope
		{
			bool ok = false;
			WinsockScope()
			{
				WSADATA data{};
				ok = WSAStartup(MAKEWORD(2, 2), &data) == 0;
			}
			~WinsockScope()
			{
				if (ok)
					WSACleanup();
			}
		};

		struct Socket
		{
			SOCKET value = INVALID_SOCKET;
			Socket() = default;
			explicit Socket(SOCKET s) : value(s) {}
			~Socket()
			{
				if (value != INVALID_SOCKET)
					closesocket(value);
			}
			Socket(const Socket&) = delete;
			Socket& operator=(const Socket&) = delete;
		};

		// The machine's first non-loopback IPv4 address (host order) from its own host name; 0 when it has none.
		unsigned long FirstNonLoopbackIpv4()
		{
			char host[256] = {};
			if (gethostname(host, sizeof(host)) != 0)
				return 0;
			addrinfo hints{};
			hints.ai_family = AF_INET;
			hints.ai_socktype = SOCK_STREAM;
			addrinfo* list = nullptr;
			if (getaddrinfo(host, nullptr, &hints, &list) != 0 || !list)
				return 0;
			unsigned long found = 0;
			for (const addrinfo* it = list; it && found == 0; it = it->ai_next)
			{
				const auto* in = reinterpret_cast<const sockaddr_in*>(it->ai_addr);
				const unsigned long address = ntohl(in->sin_addr.s_addr);
				if ((address >> 24) != 127 && address != 0)
					found = address;
			}
			freeaddrinfo(list);
			return found;
		}

		// A listener bound the way the server binds (SO_EXCLUSIVEADDRUSE, TCP) to `hostOrderAddress` on an ephemeral port.
		bool Listen(unsigned long hostOrderAddress, Socket& listener, unsigned short& port)
		{
			listener.value = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
			if (listener.value == INVALID_SOCKET)
				return false;
			BOOL exclusive = TRUE;
			setsockopt(listener.value, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&exclusive), sizeof(exclusive));
			sockaddr_in address{};
			address.sin_family = AF_INET;
			address.sin_addr.s_addr = htonl(hostOrderAddress);
			address.sin_port = 0;
			if (bind(listener.value, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == SOCKET_ERROR)
				return false;
			if (listen(listener.value, 4) == SOCKET_ERROR)
				return false;
			sockaddr_in bound{};
			int size = sizeof(bound);
			if (getsockname(listener.value, reinterpret_cast<sockaddr*>(&bound), &size) == SOCKET_ERROR)
				return false;
			port = ntohs(bound.sin_port);
			return port != 0;
		}

		// A TCP connect from source address `fromHostOrder` to `toHostOrder`:`port`. True when the connection is
		// established; when `listener` is given, the server side is accepted and its peer address returned in `peer`.
		bool Connects(unsigned long fromHostOrder, unsigned long toHostOrder, unsigned short port, SOCKET listener,
			sockaddr_in* peer)
		{
			Socket client(::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP));
			if (client.value == INVALID_SOCKET)
				return false;
			sockaddr_in source{};
			source.sin_family = AF_INET;
			source.sin_addr.s_addr = htonl(fromHostOrder);
			source.sin_port = 0;
			if (bind(client.value, reinterpret_cast<const sockaddr*>(&source), sizeof(source)) == SOCKET_ERROR)
				return false;
			u_long nonBlocking = 1;
			ioctlsocket(client.value, FIONBIO, &nonBlocking);
			sockaddr_in target{};
			target.sin_family = AF_INET;
			target.sin_addr.s_addr = htonl(toHostOrder);
			target.sin_port = htons(port);
			if (connect(client.value, reinterpret_cast<const sockaddr*>(&target), sizeof(target)) == SOCKET_ERROR &&
				WSAGetLastError() != WSAEWOULDBLOCK)
				return false;
			fd_set writable;
			fd_set failed;
			FD_ZERO(&writable);
			FD_ZERO(&failed);
			FD_SET(client.value, &writable);
			FD_SET(client.value, &failed);
			timeval wait{};
			wait.tv_sec = kConnectWaitMicroseconds / 1000000;
			wait.tv_usec = kConnectWaitMicroseconds % 1000000;
			if (select(0, nullptr, &writable, &failed, &wait) <= 0 || FD_ISSET(client.value, &failed) ||
				!FD_ISSET(client.value, &writable))
				return false;
			if (listener == INVALID_SOCKET || !peer)
				return true;
			fd_set readable;
			FD_ZERO(&readable);
			FD_SET(listener, &readable);
			timeval acceptWait{};
			acceptWait.tv_sec = kConnectWaitMicroseconds / 1000000;
			if (select(0, &readable, nullptr, nullptr, &acceptWait) <= 0)
				return false;
			int size = sizeof(*peer);
			Socket accepted(accept(listener, reinterpret_cast<sockaddr*>(peer), &size));
			return accepted.value != INVALID_SOCKET;
		}

		// A configuration file with `text`, read fresh.
		ConfigFile LoadText(const std::string& text)
		{
			VpvTestSupport::ScopedTempFile file(VpvTestSupport::UniqueTempPath("vpv-swc-sidecar-lan", ".cfg"));
			{
				std::ofstream out(file.path, std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open(), L"the fixture file opens");
				out << text;
			}
			ConfigFile config;
			Assert::IsTrue(config.Load(file.path, ConfigFile::ReadPolicy::Fresh), L"the fixture loads");
			return config;
		}

		// The value in force for a configuration: [vpv] rpc_sidecar_allow_lan through ConfigFile::TryGetBool (the
		// reader the VP-V GUI booleans use: DefaultGlobalActionFactsFor's global_hotkeys / foreground_only), the
		// policy default when the key is absent or unreadable.
		bool AllowLanOf(const ConfigFile& config)
		{
			bool value = VpvSidecarRpc::kAllowLanDefault;
			if (!config.TryGetBool(VpvSidecarRpc::kAllowLanSection, VpvSidecarRpc::kAllowLanKey, value))
				value = VpvSidecarRpc::kAllowLanDefault;
			return value;
		}

		// `text` with // and /* */ comments removed; string literals are kept whole (a "//" inside one is not a comment).
		std::string StripComments(const std::string& text)
		{
			std::string code;
			for (size_t i = 0; i < text.size(); ++i)
			{
				if (text[i] == '"')
				{
					const size_t start = i++;
					while (i < text.size() && text[i] != '"')
						i += text[i] == '\\' ? 2 : 1;
					code += text.substr(start, i - start + 1);
				}
				else if (text.compare(i, 2, "//") == 0)
				{
					const size_t lineEnd = text.find('\n', i);
					i = lineEnd == std::string::npos ? text.size() : lineEnd - 1;
				}
				else if (text.compare(i, 2, "/*") == 0)
				{
					const size_t close = text.find("*/", i + 2);
					i = close == std::string::npos ? text.size() : close + 1;
				}
				else
					code += text[i];
			}
			return code;
		}

		// The source text of a repository file with comments removed.
		std::string CodeOf(const std::string& relative)
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			const size_t at = root.rfind("\\src\\VP-V\\tests\\");
			Assert::IsTrue(at != std::string::npos, L"the repository root is found from __FILE__");
			std::ifstream in(root.substr(0, at + 1) + relative, std::ios::binary);
			Assert::IsTrue(in.is_open(), L"the server source file is found");
			const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
			return StripComments(text);
		}

		// What the owner's requirement needs of the server's code: the bind address and the peer check come from the
		// policy, no INADDR_ANY of its own, and the visible refusal line (spec text).
		bool ServerCodeFollowsThePolicy(const std::string& code, std::wstring& why)
		{
			if (code.find("BindAddressHostOrder(") == std::string::npos)
				why = L"the listener is not bound with VpvSidecarRpc::BindAddressHostOrder";
			else if (code.find("AcceptPeer(") == std::string::npos)
				why = L"accepted peers are not checked with VpvSidecarRpc::AcceptPeer";
			else if (code.find("INADDR_ANY") != std::string::npos)
				why = L"the server still names INADDR_ANY itself (the policy decides the bind address)";
			else if (code.find("refused LAN peer") == std::string::npos || code.find("rpc_sidecar_allow_lan is off") == std::string::npos)
				why = L"no 'VP-V RPC sidecar refused LAN peer <ip> (rpc_sidecar_allow_lan is off)' line";
			else
				return true;
			return false;
		}
	}

	TEST_CLASS(VpvRpcSidecarPolicyTests)
	{
	public:
		// The contract's constants. Fails on base: VpvRpcSidecarPolicy.h does not exist (compile error).
		TEST_METHOD(DefaultIsLoopbackOnly)
		{
			Assert::IsFalse(VpvSidecarRpc::kAllowLanDefault, L"owner Q7: LAN access is off by default");
			Assert::AreEqual(0, std::strcmp(VpvSidecarRpc::kAllowLanSection, "vpv"), L"the setting lives in [vpv]");
			Assert::AreEqual(0, std::strcmp(VpvSidecarRpc::kAllowLanKey, "rpc_sidecar_allow_lan"), L"the key name");
			const unsigned long loopback = INADDR_LOOPBACK;
			const unsigned long every = INADDR_ANY;
			Assert::IsTrue(VpvSidecarRpc::BindAddressHostOrder(false) == loopback, L"off: the listener binds 127.0.0.1");
			Assert::IsTrue(VpvSidecarRpc::BindAddressHostOrder(true) == every, L"on: the listener binds every interface");
			Assert::IsTrue(VpvSidecarRpc::BindAddressHostOrder(VpvSidecarRpc::kAllowLanDefault) == loopback,
				L"the default binds loopback");
		}

		// AcceptPeer: 127.0.0.0/8 always, anything else only with the setting on. Edges derived from the /8 mask:
		// 127.0.0.0 and 127.255.255.255 are inside, 126.255.255.255 and 128.0.0.0 outside.
		// Fails on base: the header does not exist (compile error); the base server's rule admits LAN peers (below).
		TEST_METHOD(NonLoopbackPeerIsRefusedByDefaultAndAcceptedOnlyWithTheSetting)
		{
			const sockaddr_in loopbacks[] = { Peer(127, 0, 0, 1), Peer(127, 0, 0, 0), Peer(127, 255, 255, 255), Peer(127, 1, 2, 3) };
			for (const sockaddr_in& peer : loopbacks)
			{
				const std::wstring ip = Dotted(ntohl(peer.sin_addr.s_addr));
				Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, false), (L"loopback refused with the setting off: " + ip).c_str());
				Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, true), (L"loopback refused with the setting on: " + ip).c_str());
			}
			const sockaddr_in others[] = { Peer(192, 168, 1, 20), Peer(10, 0, 0, 5), Peer(172, 16, 0, 1), Peer(169, 254, 3, 4),
				Peer(126, 255, 255, 255), Peer(128, 0, 0, 0), Peer(8, 8, 8, 8) };
			for (const sockaddr_in& peer : others)
			{
				const std::wstring ip = Dotted(ntohl(peer.sin_addr.s_addr));
				Assert::IsFalse(VpvSidecarRpc::AcceptPeer(peer, VpvSidecarRpc::kAllowLanDefault),
					(L"owner Q7: a non-loopback peer was accepted by default: " + ip).c_str());
				Assert::IsFalse(VpvSidecarRpc::AcceptPeer(peer, false),
					(L"owner Q7: a non-loopback peer was accepted with the setting off: " + ip).c_str());
				Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, true), (L"the setting on must admit the peer: " + ip).c_str());
			}
			// Production negative control: the base server's PrivatePeer admitted every LAN peer above that the new
			// default refuses, so the refusals are not vacuous.
			int baseAdmitted = 0;
			for (const sockaddr_in& peer : others)
				baseAdmitted += BasePrivatePeer(peer) ? 1 : 0;
			Assert::AreEqual(4, baseAdmitted, L"negative control: the base rule admits the four private-range peers");
		}

		// Real sockets (TD-35): runs unconditionally on 100% of CI hosts (no non-loopback NIC required).
		// Always proves a 127.0.0.1-bound listener refuses 127.0.0.2 while an INADDR_ANY positive-control listener
		// accepts 127.0.0.2; when a non-loopback IPv4 interface is present, also probes that LAN address.
		TEST_METHOD(LoopbackListenerIsUnreachableFromTheLanAddress)
		{
			WinsockScope winsock;
			Assert::IsTrue(winsock.ok, L"WSAStartup");
			constexpr unsigned long kAltLoopback = 0x7F000002u;   // 127.0.0.2 (host byte order)

			// Unconditional loopback-isolation check (works on NIC-less loopback-only CI hosts):
			{
				Socket listener;
				unsigned short port = 0;
				Assert::IsTrue(Listen(VpvSidecarRpc::BindAddressHostOrder(false), listener, port),
					L"the default 127.0.0.1 listener binds");
				Assert::IsFalse(Connects(kAltLoopback, kAltLoopback, port, INVALID_SOCKET, nullptr),
					L"TD-35: 127.0.0.1-bound listener must refuse connect to 127.0.0.2");
				sockaddr_in peer{};
				Assert::IsTrue(Connects(INADDR_LOOPBACK, INADDR_LOOPBACK, port, listener.value, &peer),
					L"the default listener is reachable from 127.0.0.1");
				Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, false), L"the loopback peer is accepted by default");
			}
			{
				Socket listener;
				unsigned short port = 0;
				Assert::IsTrue(Listen(INADDR_ANY, listener, port), L"positive control: INADDR_ANY listener binds");
				Assert::IsTrue(Connects(kAltLoopback, kAltLoopback, port, INVALID_SOCKET, nullptr),
					L"TD-35 positive control: INADDR_ANY listener must accept connect to 127.0.0.2");
			}

			// Additional LAN IPv4 probe whenever a non-loopback interface exists on the host:
			const unsigned long lan = FirstNonLoopbackIpv4();
			if (lan != 0)
			{
				Logger::WriteMessage((L"non-loopback IPv4 address under test: " + Dotted(lan) + L"\n").c_str());
				{
					Socket listener;
					unsigned short port = 0;
					Assert::IsTrue(Listen(VpvSidecarRpc::BindAddressHostOrder(false), listener, port), L"the default listener binds");
					Assert::IsFalse(Connects(lan, lan, port, INVALID_SOCKET, nullptr),
						(L"owner Q7: the default listener was reached from " + Dotted(lan)).c_str());
					sockaddr_in peer{};
					Assert::IsTrue(Connects(INADDR_LOOPBACK, INADDR_LOOPBACK, port, listener.value, &peer),
						L"the default listener is reachable from 127.0.0.1");
					Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, false), L"the loopback peer is accepted by default");
				}
				{
					Socket listener;
					unsigned short port = 0;
					Assert::IsTrue(Listen(VpvSidecarRpc::BindAddressHostOrder(true), listener, port), L"the LAN listener binds");
					sockaddr_in peer{};
					Assert::IsTrue(Connects(lan, lan, port, listener.value, &peer),
						(L"with the setting on the listener must be reachable from " + Dotted(lan)).c_str());
					Assert::IsTrue(lan == static_cast<unsigned long>(ntohl(peer.sin_addr.s_addr)), L"the accepted peer is the LAN address");
					Assert::IsTrue(VpvSidecarRpc::AcceptPeer(peer, true), L"with the setting on the LAN peer is accepted");
					Assert::IsFalse(VpvSidecarRpc::AcceptPeer(peer, false), L"a LAN peer reaching an every-interface listener is still refused when off");
				}
				{
					Socket listener;
					unsigned short port = 0;
					Assert::IsTrue(Listen(INADDR_ANY, listener, port), L"negative control: the base bind address binds");
					Assert::IsTrue(Connects(lan, lan, port, INVALID_SOCKET, nullptr),
						L"negative control: the base server's INADDR_ANY listener is reachable from the LAN address");
				}
			}
		}

		// The setting: absent -> off, "true" -> on, read by its key name from [vpv]; vpv.cfg's strict validation knows
		// the key and its Boolean values. Fails on base: the header does not exist (compile error); base's
		// ValidateVpvConfig also rejects "[vpv] unknown key 'rpc_sidecar_allow_lan'".
		TEST_METHOD(AllowLanSettingIsReadFromVpvAndDefaultsOff)
		{
			Assert::IsFalse(AllowLanOf(LoadText("[vpv]\npipeline_original_pathway: off\n")), L"absent key: off");
			Assert::IsFalse(AllowLanOf(LoadText("")), L"no [vpv] section: off");
			Assert::IsTrue(AllowLanOf(LoadText("[vpv]\nrpc_sidecar_allow_lan: true\n")), L"\"true\": on");
			Assert::IsFalse(AllowLanOf(LoadText("[vpv]\nrpc_sidecar_allow_lan: false\n")), L"\"false\": off");
			Assert::IsFalse(AllowLanOf(LoadText("[shortcuts]\nrpc_sidecar_allow_lan: true\n")),
				L"negative control: the key in another section does not turn it on");
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", "rpc_sidecar_allow_lan"),
				L"[vpv] rpc_sidecar_allow_lan is a known [vpv] key");
			for (const char* value : { "true", "false" })
			{
				std::string error;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(LoadText(std::string("[vpv]\nrpc_sidecar_allow_lan: ") + value + "\n"), error),
					(L"vpv.cfg validation refuses rpc_sidecar_allow_lan: " + std::wstring(error.begin(), error.end())).c_str());
			}
			std::string error;
			Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(LoadText("[vpv]\nrpc_sidecar_allow_lan: maybe\n"), error),
				L"negative control: a non-Boolean value is a validation fault");
		}

		// Structural: the server takes its bind address and peer check from the policy and writes the refusal line.
		// A runtime test of VpvRpcSidecarServer itself needs its Start signature for allowLan, which the contract does
		// not pin. Fails on base: VpvRpcSidecarServer.cpp binds htonl(INADDR_ANY) and filters with PrivatePeer only.
		TEST_METHOD(SidecarServerUsesThePolicy)
		{
			std::wstring why;
			Assert::IsTrue(ServerCodeFollowsThePolicy(CodeOf("src\\VP-V\\gui\\VpvRpcSidecarServer.cpp"), why), why.c_str());
			// Negative control: the base server's lines fail the check.
			const std::string baseShape =
				"address.sin_addr.s_addr = htonl(INADDR_ANY);\n"
				"if (PrivatePeer(peer)) { HandleClient(client); } else { closesocket(client); }\n";
			std::wstring baseWhy;
			Assert::IsFalse(ServerCodeFollowsThePolicy(baseShape, baseWhy), L"negative control: the base shape passes the check");
			// Negative control: a comment naming the policy calls does not satisfy the check.
			const std::string commentOnly =
				"// BindAddressHostOrder( AcceptPeer( \"refused LAN peer\" \"rpc_sidecar_allow_lan is off\"\n"
				"address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);\n";
			std::wstring commentWhy;
			Assert::IsFalse(ServerCodeFollowsThePolicy(StripComments(commentOnly), commentWhy),
				L"negative control: names in a comment pass the check");
		}

	};

	TEST_CLASS(VpvRpcCgnatAndTargetShaderChordTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap19IsPrivatePeerCgnatRfc6598Boundaries)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap19IsPrivatePeerCgnatRfc6598Boundaries)
		{
			Assert::IsFalse(VpvSidecarRpc::IsPrivatePeer(Peer(100, 63, 255, 255)),
				L"GAP-19: 100.63.255.255 is immediately below 100.64.0.0/10");
			Assert::IsTrue(VpvSidecarRpc::IsPrivatePeer(Peer(100, 64, 0, 0)),
				L"GAP-19: 100.64.0.0 is start of RFC 6598 CGNAT");
			Assert::IsTrue(VpvSidecarRpc::IsPrivatePeer(Peer(100, 64, 0, 1)),
				L"GAP-19: 100.64.0.1 is inside RFC 6598 CGNAT");
			Assert::IsTrue(VpvSidecarRpc::IsPrivatePeer(Peer(100, 127, 255, 254)),
				L"GAP-19: 100.127.255.254 is inside RFC 6598 CGNAT");
			Assert::IsTrue(VpvSidecarRpc::IsPrivatePeer(Peer(100, 127, 255, 255)),
				L"GAP-19: 100.127.255.255 is end of RFC 6598 CGNAT");
			Assert::IsFalse(VpvSidecarRpc::IsPrivatePeer(Peer(100, 128, 0, 0)),
				L"GAP-19: 100.128.0.0 is immediately above 100.64.0.0/10");

			Assert::IsFalse(VpvSidecarRpc::IsPrivatePeer(Peer(8, 8, 8, 8)));
			Assert::IsTrue(VpvSidecarRpc::AcceptPeer(Peer(8, 8, 8, 8), true),
				L"GAP-19: AcceptPeer(8.8.8.8, true) must stay true");
			Assert::IsFalse(VpvSidecarRpc::AcceptPeer(Peer(100, 64, 0, 1), false),
				L"GAP-19: CGNAT peer is refused when allowLan is false");
			Assert::IsTrue(VpvSidecarRpc::AcceptPeer(Peer(100, 64, 0, 1), true),
				L"GAP-19: CGNAT peer is accepted when allowLan is true");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(Gap16TargetShaderPolicyChordCanonicalizationEscapingAndMatching)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap16TargetShaderPolicyChordCanonicalizationEscapingAndMatching)
		{
			struct SelectionResetGuard
			{
				SelectionResetGuard() { Vpv::TargetShaderPolicy::ResetTargetShaderSelections(); }
				~SelectionResetGuard() { Vpv::TargetShaderPolicy::ResetTargetShaderSelections(); }
			} resetGuard;

			bool declares = false;
			std::string reason;
			Assert::IsTrue(TargetShaderWhenDeclaresKeyPolicy("${key} == \"shift + ctrl + f5\"", "Ctrl+Shift+F5", declares, reason));
			Assert::IsTrue(declares, L"GAP-16: canonicalized chord must match Ctrl+Shift+F5");
			Assert::IsTrue(TargetShaderWhenDeclaresKeyPolicy("${key} == \"shift + ctrl + f5\"", "ctrl+shift+f5", declares, reason));
			Assert::IsTrue(declares, L"GAP-16: case-insensitive chord must match");
			Assert::IsTrue(TargetShaderWhenDeclaresKeyPolicy("${key} == \"shift + ctrl + f5\"", "Ctrl+Shift+F6", declares, reason));
			Assert::IsFalse(declares, L"GAP-16 negative control: Ctrl+Shift+F6 must not match Ctrl+Shift+F5");

			const ConfigFile validCfg = LoadText(
				"[shader.grp.a]\n"
				"shortcut: shift + ctrl + f5\n");
			std::vector<std::string> names;
			reason.clear();
			Assert::IsTrue(Vpv::TargetShaderPolicy::ResolveTargetShaderKeyWithSource(
				validCfg, "ctrl+shift+f5", nullptr, names, reason),
				L"GAP-16: ResolveTargetShaderKeyWithSource must match canonicalized ctrl+shift+f5");
			Assert::AreEqual(size_t(1u), names.size());
			Assert::AreEqual(std::string("grp.a"), names[0]);

			Vpv::TargetShaderPolicy::ResetTargetShaderSelections();
			names.clear();
			reason.clear();
			Assert::IsFalse(Vpv::TargetShaderPolicy::ResolveTargetShaderKeyWithSource(
				validCfg, "Ctrl+Shift+F6", nullptr, names, reason),
				L"GAP-16 negative control: Ctrl+Shift+F6 must not match grp.a");
			Assert::IsTrue(names.empty());

			const ConfigFile quotedCfg = LoadText(
				"[shader.bad.x]\n"
				"shortcut: bad\"\\chord\n");
			Vpv::TargetShaderPolicy::ResetTargetShaderSelections();
			names.clear();
			reason.clear();
			Assert::IsFalse(Vpv::TargetShaderPolicy::ResolveTargetShaderKeyWithSource(
				quotedCfg, "Ctrl+Shift+F5", nullptr, names, reason),
				L"GAP-16 negative control: escaped embedded quotes/backslashes must be rejected cleanly");
		}
	};

	TEST_CLASS(VpvRpcClientAndProjectorGateTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap15VpvRpcClientFramingTimeoutAndProjectorTestGate)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap15VpvRpcClientFramingTimeoutAndProjectorTestGate)
		{
			WinsockScope winsock;
			Assert::IsTrue(winsock.ok, L"GAP-15: WSAStartup failed");

			// LIFO teardown closes listener and wakes any stalled server callback BEFORE joining serverThread,
			// guaranteeing zero hang even if a pre-connect check throws.
			struct ScopedLoopbackRpcServer
			{
				SOCKET listener = INVALID_SOCKET;
				std::mutex mu;
				std::condition_variable cv;
				bool stop = false;
				std::thread serverThread;

				~ScopedLoopbackRpcServer()
				{
					{
						std::lock_guard<std::mutex> lk(mu);
						stop = true;
					}
					cv.notify_all();
					if (listener != INVALID_SOCKET)
					{
						closesocket(listener);
						listener = INVALID_SOCKET;
					}
					if (serverThread.joinable())
						serverThread.join();
				}
			};

			auto runScenario = [](
				const std::function<void(SOCKET, ScopedLoopbackRpcServer&)>& serverAction,
				const std::function<void(uint16_t basePort)>& clientAction)
			{
				ScopedLoopbackRpcServer srv;
				srv.listener = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
				Assert::IsTrue(srv.listener != INVALID_SOCKET, L"GAP-15: socket() failed");
				sockaddr_in addr{};
				addr.sin_family = AF_INET;
				addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
				addr.sin_port = 0;
				Assert::AreEqual(0, ::bind(srv.listener, reinterpret_cast<const sockaddr*>(&addr), sizeof(addr)));
				Assert::AreEqual(0, ::listen(srv.listener, 4));
				int addrLen = sizeof(addr);
				Assert::AreEqual(0, ::getsockname(srv.listener, reinterpret_cast<sockaddr*>(&addr), &addrLen));
				const uint16_t sidecarPort = ntohs(addr.sin_port);
				Assert::IsTrue(sidecarPort >= 2u, L"GAP-15: ephemeral port must allow sidecarPort - 1");
				const uint16_t basePort = static_cast<uint16_t>(sidecarPort - 1u);
				Assert::AreEqual(sidecarPort, VpvSidecarRpc::SidecarPortFor(basePort));

				SOCKET listenHandle = srv.listener;
				srv.serverThread = std::thread([listenHandle, &srv, &serverAction]() {
					Socket client(::accept(listenHandle, nullptr, nullptr));
					if (client.value == INVALID_SOCKET)
						return;
					std::array<uint8_t, VpvSidecarRpc::kHeaderBytes> hdr{};
					size_t got = 0;
					while (got < hdr.size())
					{
						const int n = ::recv(client.value, reinterpret_cast<char*>(hdr.data() + got),
							static_cast<int>(hdr.size() - got), 0);
						if (n <= 0)
							return;
						got += static_cast<size_t>(n);
					}
					uint16_t reqOp = 0;
					uint32_t reqLen = 0;
					if (VpvSidecarRpc::ParseHeader(hdr.data(), hdr.size(), reqOp, reqLen) && reqLen > 0)
					{
						std::vector<uint8_t> reqBody(reqLen);
						size_t bodyGot = 0;
						while (bodyGot < reqLen)
						{
							const int n = ::recv(client.value, reinterpret_cast<char*>(reqBody.data() + bodyGot),
								static_cast<int>(reqLen - bodyGot), 0);
							if (n <= 0)
								return;
							bodyGot += static_cast<size_t>(n);
						}
					}
					serverAction(client.value, srv);
				});

				clientAction(basePort);
			};

			// (a) Immediate closesocket before replying -> exact early-EOF message on both RunProjectorTest and Calibration.
			runScenario(
				[](SOCKET, ScopedLoopbackRpcServer&) {},
				[](uint16_t basePort) {
					VpvRpcClient::ProjectorTestResult res;
					std::string err;
					Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err));
					Assert::AreEqual(std::string("VideoProcessor closed the connection before replying."), err);
				});
			runScenario(
				[](SOCKET, ScopedLoopbackRpcServer&) {},
				[](uint16_t basePort) {
					std::string status, err;
					Assert::IsFalse(VpvRpcClient::Calibration("127.0.0.1", basePort, "status", "", status, err));
					Assert::AreEqual(std::string("VideoProcessor closed the connection before replying."), err);
				});

			// (b) Truncated payload close -> exact incomplete-payload message.
			runScenario(
				[](SOCKET client, ScopedLoopbackRpcServer&) {
					ConfigurationRpcProtocol::Frame f;
					f.operation = static_cast<uint16_t>(VpvRpcClient::kOpProjectorTest | ConfigurationRpcProtocol::ResponseFlag);
					f.payload.assign(64u, 0xABu);
					const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(f);
					(void)::send(client, reinterpret_cast<const char*>(wire.data()),
						static_cast<int>(VpvSidecarRpc::kHeaderBytes + 4u), 0);
				},
				[](uint16_t basePort) {
					VpvRpcClient::ProjectorTestResult res;
					std::string err;
					Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err));
					Assert::AreEqual(std::string("Incomplete RPC response payload from VideoProcessor."), err);
				});

			// (c) Stall past SO_RCVTIMEO (timeoutMs) -> exact timeout error message, waking server immediately on client return.
			runScenario(
				[](SOCKET, ScopedLoopbackRpcServer& srv) {
					std::unique_lock<std::mutex> lk(srv.mu);
					srv.cv.wait_for(lk, std::chrono::seconds(60), [&srv] { return srv.stop; });
				},
				[](uint16_t basePort) {
					VpvRpcClient::ProjectorTestResult res;
					std::string err;
					Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err),
						L"GAP-15(c): server stall past SO_RCVTIMEO must fail RunProjectorTest");
					Assert::AreEqual(std::string("Timed out waiting for VideoProcessor to reply."), err);
				});

			// (d) Oversized Calibration request (> MaximumPayloadBytes - 4) & oversized response header (> kMaxPayloadBytes, > 64 KiB) + unexpected op rejection.
			{
				std::string status, err;
				const std::string overRpcLimit(ConfigurationRpcProtocol::MaximumPayloadBytes, 'x');
				Assert::IsFalse(VpvRpcClient::Calibration("127.0.0.1", 12345u, overRpcLimit, "", status, err),
					L"GAP-15(d): oversized command string must fail Calibration before socket connect");
				Assert::AreEqual(std::string("Calibration request exceeded the RPC limit."), err);
			}
			runScenario(
				[](SOCKET client, ScopedLoopbackRpcServer&) {
					std::array<uint8_t, VpvSidecarRpc::kHeaderBytes> badHdr{};
					std::memcpy(badHdr.data(), VpvSidecarRpc::kMagic, 4u);
					badHdr[4] = 1u;
					badHdr[5] = 0u;
					const uint16_t op = static_cast<uint16_t>(VpvRpcClient::kOpCalibration | ConfigurationRpcProtocol::ResponseFlag);
					badHdr[6] = static_cast<uint8_t>(op & 0xFFu);
					badHdr[7] = static_cast<uint8_t>((op >> 8u) & 0xFFu);
					const uint32_t hugeLen = VpvSidecarRpc::kMaxPayloadBytes + 1u;
					badHdr[8] = static_cast<uint8_t>(hugeLen & 0xFFu);
					badHdr[9] = static_cast<uint8_t>((hugeLen >> 8u) & 0xFFu);
					badHdr[10] = static_cast<uint8_t>((hugeLen >> 16u) & 0xFFu);
					badHdr[11] = static_cast<uint8_t>((hugeLen >> 24u) & 0xFFu);
					(void)::send(client, reinterpret_cast<const char*>(badHdr.data()), static_cast<int>(badHdr.size()), 0);
				},
				[](uint16_t basePort) {
					std::string status, err;
					Assert::IsFalse(VpvRpcClient::Calibration("127.0.0.1", basePort, "status", "", status, err));
					Assert::AreEqual(std::string("Invalid RPC response header from VideoProcessor."), err);
				});
			runScenario(
				[](SOCKET client, ScopedLoopbackRpcServer&) {
					ConfigurationRpcProtocol::Frame mismatch;
					mismatch.operation = static_cast<uint16_t>(VpvRpcClient::kOpProjectorTest | ConfigurationRpcProtocol::ResponseFlag);
					ConfigurationRpcProtocol::WriteString(mismatch.payload, "wrong-op");
					const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(mismatch);
					(void)::send(client, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0);
				},
				[](uint16_t basePort) {
					std::string status, err;
					Assert::IsFalse(VpvRpcClient::Calibration("127.0.0.1", basePort, "status", "", status, err));
					Assert::AreEqual(std::string("Unexpected RPC response operation from VideoProcessor."), err);
				});

			// (e) Real VpvGui::ProjectorTestGate duplicate rejection ("A projector test is already running.") + HandleDone re-arm,
			//     exercised both directly and over VpvRpcClient wire exchange, plus valid Calibration positive control.
			VpvGui::ProjectorTestGate<> gate;
			auto slot1 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
			slot1->request.operation = VpvRpcClient::kOpProjectorTest;
			std::shared_ptr<VpvGui::ProjectorTestShared> shared1;
			std::string gateErr;
			Assert::IsTrue(gate.TryAcquire(slot1, shared1, &gateErr), L"GAP-15(e): first ProjectorTestGate acquire must succeed");
			Assert::IsTrue(gate.HasPending());
			Assert::IsNotNull(shared1.get());
			Assert::IsTrue(gateErr.empty());

			// Duplicate request while slot1 is still running -> rejected by real ProjectorTestGate with busy error frame.
			auto slot2 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
			slot2->request.operation = VpvRpcClient::kOpProjectorTest;
			std::shared_ptr<VpvGui::ProjectorTestShared> shared2;
			Assert::IsFalse(gate.TryAcquire(slot2, shared2, &gateErr),
				L"GAP-15(e): concurrent ProjectorTestGate acquire must be rejected");
			Assert::IsNull(shared2.get());
			Assert::AreEqual(std::string("A projector test is already running."), gateErr);
			Assert::IsTrue((slot2->response.operation & ConfigurationRpcProtocol::ErrorFlag) != 0);

			runScenario(
				[&slot2](SOCKET client, ScopedLoopbackRpcServer&) {
					const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(slot2->response);
					(void)::send(client, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0);
				},
				[](uint16_t basePort) {
					VpvRpcClient::ProjectorTestResult res;
					std::string err;
					Assert::IsFalse(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err));
					Assert::AreEqual(std::string("A projector test is already running."), err);
				});

			// Complete slot1 via HandleDone and verify gate re-arms cleanly for slot3.
			{
				std::lock_guard<std::mutex> lk(shared1->mutex);
				shared1->response.operation = static_cast<uint16_t>(
					VpvRpcClient::kOpProjectorTest | ConfigurationRpcProtocol::ResponseFlag);
				shared1->response.payload.push_back(1u);
				shared1->response.payload.push_back(0u);
				ConfigurationRpcProtocol::WriteString(shared1->response.payload, "PASS: RS-232 OK");
				ConfigurationRpcProtocol::WriteString(shared1->response.payload, "detail line");
				shared1->done = true;
			}
			std::shared_ptr<VpvGui::ProjectorTestPendingSlot> completedSlot;
			gate.HandleDone([&completedSlot](const std::shared_ptr<VpvGui::ProjectorTestPendingSlot>& s) {
				completedSlot = s;
			});
			Assert::IsFalse(gate.HasPending(), L"GAP-15(e): HandleDone must clear pending state");
			Assert::IsTrue(completedSlot == slot1);

			auto slot3 = std::make_shared<VpvGui::ProjectorTestPendingSlot>();
			slot3->request.operation = VpvRpcClient::kOpProjectorTest;
			std::shared_ptr<VpvGui::ProjectorTestShared> shared3;
			Assert::IsTrue(gate.TryAcquire(slot3, shared3, &gateErr),
				L"GAP-15(e): ProjectorTestGate must re-arm cleanly after HandleDone");
			Assert::IsTrue(gate.HasPending());
			gate.HandleDone();
			Assert::IsFalse(gate.HasPending());

			runScenario(
				[&slot1](SOCKET client, ScopedLoopbackRpcServer&) {
					const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(slot1->response);
					(void)::send(client, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0);
				},
				[](uint16_t basePort) {
					VpvRpcClient::ProjectorTestResult res;
					std::string err;
					Assert::IsTrue(VpvRpcClient::RunProjectorTest("127.0.0.1", basePort, res, err));
					Assert::IsTrue(res.pass && !res.refused);
					Assert::AreEqual(std::string("PASS: RS-232 OK"), res.summary);
					Assert::AreEqual(std::string("detail line"), res.details);
				});

			runScenario(
				[](SOCKET client, ScopedLoopbackRpcServer&) {
					ConfigurationRpcProtocol::Frame f;
					f.operation = static_cast<uint16_t>(VpvRpcClient::kOpCalibration | ConfigurationRpcProtocol::ResponseFlag);
					ConfigurationRpcProtocol::WriteString(f.payload, "state=idle");
					const std::vector<uint8_t> wire = VpvSidecarRpc::EncodeFrame(f);
					(void)::send(client, reinterpret_cast<const char*>(wire.data()), static_cast<int>(wire.size()), 0);
				},
				[](uint16_t basePort) {
					std::string status, err;
					Assert::IsTrue(VpvRpcClient::Calibration("127.0.0.1", basePort, "status", "", status, err));
					Assert::AreEqual(std::string("state=idle"), status);
				});
		}
	};

	TEST_CLASS(VpvSchemaChordAndSectionValidationTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap16SchemaKeyChordValidationAndVpvToastKeys)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap16SchemaKeyChordValidationAndVpvToastKeys)
		{
			// 1. Vpv::RuleExpression::Validate chord validation & canonicalization via Matches.
			{
				std::string err;
				Assert::IsFalse(Vpv::RuleExpression::Validate("${key} != \"Ctrl+1\"", err, true),
					L"GAP-16: ${key} != \"Ctrl+1\" must be rejected");
				Assert::IsFalse(Vpv::RuleExpression::Validate("${key} ~= \"Ctrl+1\"", err, true),
					L"GAP-16: ${key} ~= \"Ctrl+1\" must be rejected");
				Assert::IsFalse(Vpv::RuleExpression::Validate("${key} == \"NotAChord\"", err, true),
					L"GAP-16: ${key} == \"NotAChord\" must be rejected");
				Assert::IsTrue(Vpv::RuleExpression::Validate("${key} == \"shift + ctrl + f5\"", err, true),
					L"GAP-16: ${key} == \"shift + ctrl + f5\" must be accepted");

				const DisplayRuleExpression::ValueLookup lookupF5 = [](const std::string& var, std::string& val) -> bool {
					if (var == "key") { val = "Ctrl+Shift+F5"; return true; }
					return false;
				};
				const DisplayRuleExpression::ValueLookup lookupF6 = [](const std::string& var, std::string& val) -> bool {
					if (var == "key") { val = "Ctrl+Shift+F6"; return true; }
					return false;
				};
				int spec = 0;
				Assert::IsTrue(Vpv::RuleExpression::Matches("${key} == \"shift + ctrl + f5\"", lookupF5, spec, err, true),
					L"GAP-16: Vpv::RuleExpression must canonicalize 'shift + ctrl + f5' -> 'Ctrl+Shift+F5'");
				Assert::IsFalse(Vpv::RuleExpression::Matches("${key} == \"shift + ctrl + f5\"", lookupF6, spec, err, true),
					L"GAP-16 negative control: canonicalized chord must not match Ctrl+Shift+F6");
			}

			// 2. [vprenderer] / [vprenderer.Default] rpc_sidecar_allow_lan & activity_toast* rejected vs [vpv] accepted.
			{
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vprenderer]\nrpc_sidecar_allow_lan: true\n"), err),
					L"GAP-16: [vprenderer] rpc_sidecar_allow_lan must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vprenderer]\nactivity_toast: brief\n"), err),
					L"GAP-16: [vprenderer] activity_toast must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vprenderer.Default]\nactivity_toast: brief\n"), err),
					L"GAP-16: [vprenderer.Default] activity_toast must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vprenderer.Default]\nactivity_toast_corner: bottom-right\n"), err),
					L"GAP-16: [vprenderer.Default] activity_toast_corner must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vprenderer.Default]\nactivity_toast_seconds: 5\n"), err),
					L"GAP-16: [vprenderer.Default] activity_toast_seconds must be rejected");
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nrpc_sidecar_allow_lan: true\n"), err),
					L"GAP-16: [vpv] rpc_sidecar_allow_lan: true must be accepted");
			}

			// 3. [vpv] activity_toast* validation (including hyphenated bottom-right vs rejected underscore bottom_right).
			{
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast: bogus\n"), err),
					L"GAP-16: [vpv] activity_toast: bogus must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast_corner: middle\n"), err),
					L"GAP-16: [vpv] activity_toast_corner: middle must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast_corner: bottom_right\n"), err),
					L"GAP-16: underscore bottom_right must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast_seconds: -5\n"), err),
					L"GAP-16: negative activity_toast_seconds must be rejected");
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast_seconds: 61\n"), err),
					L"GAP-16: >60 activity_toast_seconds must be rejected");

				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast: brief\nactivity_toast_corner: bottom-right\nactivity_toast_seconds: 5\n"), err),
					(L"GAP-16 positive control: valid [vpv] activity_toast* with bottom-right must pass: " +
						std::wstring(err.begin(), err.end())).c_str());
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(
					LoadText("[vpv]\nactivity_toast: detailed\nactivity_toast_corner: bottom-left\nactivity_toast_seconds: 4\n"), err),
					(L"GAP-16 positive control: valid [vpv] activity_toast* with bottom-left must pass: " +
						std::wstring(err.begin(), err.end())).c_str());
			}
		}
	};
}
