// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// SW-HOSTCORE item 2 (CORE-6 = SK-9): the renderer's DestroyImpl-only branches (UnregisterSceneTestHost, AfterRetire, the
// retire paths) freed the ImplState without the hub's GpuReleased bookkeeping, so the hub kept the Original-pathway fact,
// the fix-switch word and the host record under a freed address: a new ImplState at that address read stale facts, and 16
// such cycles filled the 16-slot pathway table (the 17th renderer's Original gate was then refused).
// CONTRACT (swc-hostcore-spec.md item 2):
//   void   Vpv::Hub::ExtensionHub::ForgetHost(const void* host);   exactly the GpuReleased/Shutdown bookkeeping for one host
//   size_t Vpv::Hub::ExtensionHub::PathwayEntryCount() const;      occupied pathway slots
//   VpvHostStore::DestroyImpl(h) calls ExtensionHub::Instance().ForgetHost(h) unconditionally (idempotent).
// The hub tests run on the test binary's own hub (ExtensionHub.cpp is compiled into this project). DestroyImpl compiles
// only into the renderer DLLs (VpvHostState.h is included by VpvHostImpl.cpp alone) and no test export reaches it, so its
// wiring is checked on the source text (the OriginalPathwaySiteGateTests style), with a negative control on the scanner.
// On e25669215 this file does not compile: ForgetHost and PathwayEntryCount do not exist (that is the RED).

#include <VP-V/host/RendererExtension.h>
#include "../../core/hub/ExtensionHub.h"

#include <algorithm>
#include <array>
#include <cstdint>
#include <fstream>
#include <iterator>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace HubForgetHostTestsNs
{
	namespace
	{
		namespace RE = RendererExtension;

		// The hub's pathway table capacity: ExtensionHub.h declares `HostAtomicWordSlots<16> pathway_`. One more host than
		// slots is the smallest cycle count that overflows a table that never releases (whatever other tests left in it).
		constexpr size_t kPathwaySlots = Vpv::Hub::HostAtomicWordSlots<16>::Capacity();
		constexpr size_t kCycles = kPathwaySlots + 1;

		void Lifecycle(Vpv::Hub::ExtensionHub& hub, RE::Lifecycle kind, const void* host)
		{
			RE::LifecycleFacts f;
			f.kind = kind;
			f.host = host;
			hub.OnLifecycle(f);
		}

		// No module sees the test's lifecycle calls; the registry is left empty, as HookLayerTests leaves it.
		struct NoModules
		{
			NoModules() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			~NoModules() { Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
		};

		std::string RepoRoot()
		{
			std::string path = __FILE__;
			std::replace(path.begin(), path.end(), '/', '\\');
			path.resize(path.rfind("\\src\\") + 1);
			return path;
		}

		std::string ReadFile(const std::string& path)
		{
			std::ifstream file(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
		}

		// The body (between the matching braces) of the first function whose text starts with `signature`, and the name of
		// its first parameter (the identifier before the first ',' or ')' after the signature). Empty when not found.
		bool FunctionBody(const std::string& text, const std::string& signature, std::string& body, std::string& param)
		{
			const size_t at = text.find(signature);
			if (at == std::string::npos)
				return false;
			const size_t close = text.find_first_of(",)", at + signature.size());
			if (close == std::string::npos)
				return false;
			param = text.substr(at + signature.size(), close - at - signature.size());
			param.erase(0, param.find_first_not_of(" \t*&"));
			param.erase(param.find_last_not_of(" \t") + 1);
			const size_t open = text.find('{', close);
			if (open == std::string::npos)
				return false;
			int depth = 0;
			for (size_t i = open; i < text.size(); ++i)
			{
				if (text[i] == '{')
					++depth;
				else if (text[i] == '}' && --depth == 0)
				{
					body = text.substr(open + 1, i - open - 1);
					return !param.empty();
				}
			}
			return false;
		}

		// `code` without // and /* */ comments (string literals are not special-cased: DestroyImpl has none).
		std::string StripComments(const std::string& code)
		{
			std::string out;
			size_t i = 0;
			while (i < code.size())
			{
				if (code.compare(i, 2, "//") == 0)
				{
					i = code.find('\n', i);
					if (i == std::string::npos)
						break;
				}
				else if (code.compare(i, 2, "/*") == 0)
				{
					const size_t end = code.find("*/", i + 2);
					i = end == std::string::npos ? code.size() : end + 2;
				}
				else
				{
					out += code[i];
					++i;
				}
			}
			return out;
		}

		// True when the (comment-stripped) body of `signature` calls a member ForgetHost (`.ForgetHost(` or `->ForgetHost(`)
		// on its own (first) parameter: the hub's, however it is reached.
		bool BodyForgetsItsHost(const std::string& text, const std::string& signature)
		{
			std::string body;
			std::string param;
			if (!FunctionBody(text, signature, body, param))
				return false;
			const std::string code = StripComments(body);
			const std::string call = "ForgetHost(" + param + ")";
			for (size_t at = code.find(call); at != std::string::npos; at = code.find(call, at + 1))
			{
				size_t before = at;
				while (before > 0 && (code[before - 1] == ' ' || code[before - 1] == '\t'))
					--before;
				if (before >= 1 && (code[before - 1] == '.' || (before >= 2 && code.compare(before - 2, 2, "->") == 0)))
					return true;
			}
			return false;
		}
	}

	TEST_CLASS(HubForgetHostTests)
	{
	public:
		// RED on e25669215 (does not compile: no ForgetHost). The state a DestroyImpl-only branch used to leave behind.
		TEST_METHOD(ForgetHostDropsTheOriginalFactFixBitsAndHostRecord)
		{
			NoModules none;
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			int host = 0;
			Lifecycle(hub, RE::Lifecycle::GpuCreated, &host);
			Assert::IsTrue(hub.NoteOriginalPathway(&host, true), L"Original fact recorded");
			Assert::IsTrue(hub.NoteFixSwitches(&host, 0x5u), L"fix switches recorded");
			uint32_t bits = 0;
			Assert::IsTrue(hub.OriginalPathway(&host) && hub.FixSwitchBits(&host, bits) && bits == 0x5u && hub.HasHost(&host));
			hub.ForgetHost(&host);
			Assert::IsFalse(hub.OriginalPathway(&host), L"a new ImplState at this address must not read Original");
			Assert::IsFalse(hub.FixSwitchBits(&host, bits), L"no stale fix-switch word");
			Assert::IsFalse(hub.HasHost(&host), L"no host record keyed by the freed address");
			hub.ForgetHost(&host);   // idempotent: DestroyImpl calls it unconditionally, also after a GpuReleased
			hub.ForgetHost(nullptr);
			Assert::IsFalse(hub.HasHost(&host));
		}

		// RED on e25669215 (does not compile; behaviourally the 17th note is refused: the 16-slot table is full).
		TEST_METHOD(SeventeenCreateNoteDestroyCyclesKeepThePathwayTableFlat)
		{
			NoModules none;
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			std::array<int, kCycles> hosts{};
			const size_t before = hub.PathwayEntryCount();
			for (size_t i = 0; i < kCycles; ++i)
			{
				Lifecycle(hub, RE::Lifecycle::GpuCreated, &hosts[i]);
				Assert::IsTrue(hub.NoteOriginalPathway(&hosts[i], (i % 2) == 0), L"every cycle's Original gate is recorded");
				Assert::IsTrue(hub.NoteFixSwitches(&hosts[i], static_cast<uint32_t>(i)), L"every cycle's fix word is recorded");
				Assert::AreEqual<size_t>(before + 1, hub.PathwayEntryCount(), L"one slot while the host lives");
				hub.ForgetHost(&hosts[i]);   // the DestroyImpl-only teardown (no GpuReleased)
				Assert::AreEqual<size_t>(before, hub.PathwayEntryCount(), L"the slot is released with the host");
			}
		}

		// Negative control: without ForgetHost the same cycles DO fill the table (the overflow the fix removes is live), and
		// the entry count tracks occupancy up to the capacity.
		TEST_METHOD(WithoutForgetHostTheSameCyclesFillThePathwayTable)
		{
			NoModules none;
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			std::array<int, kCycles> hosts{};
			size_t refused = 0;
			for (size_t i = 0; i < kCycles; ++i)
				if (!hub.NoteOriginalPathway(&hosts[i], true))
					++refused;
			Assert::IsTrue(refused >= 1, L"17 live hosts cannot fit 16 slots");
			Assert::AreEqual<size_t>(kPathwaySlots, hub.PathwayEntryCount(), L"the table is full");
			for (int& h : hosts)
				hub.ForgetHost(&h);
			Assert::IsTrue(hub.PathwayEntryCount() < kPathwaySlots, L"forgetting the test's hosts frees their slots");
		}

		// Guard: the GpuReleased branch still releases everything (it now calls ForgetHost).
		// CPU only: "Gpu" is the GpuReleased lifecycle enum in the name; no GPU device is created.
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuReleasedStillForgetsTheHost)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuReleasedStillForgetsTheHost)
		{
			NoModules none;
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			int host = 0;
			const size_t before = hub.PathwayEntryCount();
			Lifecycle(hub, RE::Lifecycle::GpuCreated, &host);
			hub.NoteOriginalPathway(&host, true);
			hub.NoteFixSwitches(&host, 0x3u);
			Lifecycle(hub, RE::Lifecycle::GpuReleased, &host);
			uint32_t bits = 0;
			Assert::IsFalse(hub.OriginalPathway(&host));
			Assert::IsFalse(hub.FixSwitchBits(&host, bits));
			Assert::IsFalse(hub.HasHost(&host));
			Assert::AreEqual<size_t>(before, hub.PathwayEntryCount());
		}

		// RED on e25669215: VpvHostStore::DestroyImpl only erases the ImplState. Structural (no test seam reaches the DLL).
		TEST_METHOD(DestroyImplForgetsTheHostInTheHub)
		{
			const std::string text = ReadFile(RepoRoot() + "src\\VP-V\\host\\VpvHostState.h");
			Assert::IsFalse(text.empty(), L"VpvHostState.h read");
			Assert::IsTrue(BodyForgetsItsHost(text, "inline void DestroyImpl(const void* "),
				L"DestroyImpl(h) calls the hub's ForgetHost(h)");
		}

		// Negative control of the scanner: a DestroyImpl that does not forget its host, or forgets another one, is caught.
		TEST_METHOD(DestroyImplScannerCatchesAMissingOrWrongForget)
		{
			const std::string missing = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n\tImplMap().erase(billImpl);\n}\n";
			const std::string other = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n"
				"\tVpv::Hub::ExtensionHub::Instance().ForgetHost(nullptr);\n}\n";
			const std::string good = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n"
				"\tVpv::Hub::ExtensionHub::Instance().ForgetHost(billImpl);\n}\n";
			const std::string commented = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n"
				"\t// Vpv::Hub::ExtensionHub::Instance().ForgetHost(billImpl);\n\t/* hub.ForgetHost(billImpl); */\n}\n";
			const std::string viaReference = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n"
				"\tVpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();\n\thub.ForgetHost(billImpl);\n}\n";
			const std::string viaPointer = "inline void DestroyImpl(const void* billImpl) noexcept\n{\n"
				"\tHubOf()->ForgetHost(billImpl);\n}\n";
			const std::string signature = "inline void DestroyImpl(const void* ";
			Assert::IsFalse(BodyForgetsItsHost(missing, signature), L"no call");
			Assert::IsFalse(BodyForgetsItsHost(other, signature), L"another host");
			Assert::IsFalse(BodyForgetsItsHost(commented, signature), L"a commented-out call is not a call");
			Assert::IsTrue(BodyForgetsItsHost(good, signature), L"the scanner accepts the contract form");
			Assert::IsTrue(BodyForgetsItsHost(viaReference, signature), L"the scanner accepts a member call through a reference");
			Assert::IsTrue(BodyForgetsItsHost(viaPointer, signature), L"the scanner accepts a member call through a pointer");
		}
	};
}
