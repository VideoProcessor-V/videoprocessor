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

		// Real sockets: a listener bound with BindAddressHostOrder(false) is unreachable from the machine's first
		// non-loopback IPv4 address and reachable from 127.0.0.1; with true the non-loopback address connects, and
		// AcceptPeer still refuses that peer unless the setting is on. A machine with no non-loopback IPv4 address
		// cannot run it: SKIP-NO-HARDWARE (HardwarePrerequisites; fails under VP_TEST_REQUIRE_HARDWARE=1).
		// Production negative control: a listener bound to htonl(INADDR_ANY), as the base server binds, IS reachable
		// from that address, so "unreachable" is a property of the policy's bind address, not of the machine.
		// Fails on base: the header does not exist (compile error).
		TEST_METHOD(LoopbackListenerIsUnreachableFromTheLanAddress)
		{
			WinsockScope winsock;
			Assert::IsTrue(winsock.ok, L"WSAStartup");
			const unsigned long lan = FirstNonLoopbackIpv4();
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Hardware,
				"VpvRpcSidecarPolicyTests::LoopbackListenerIsUnreachableFromTheLanAddress", lan != 0,
				"no non-loopback IPv4 address on this machine (a LAN peer cannot be simulated)"))
				return;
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
}
