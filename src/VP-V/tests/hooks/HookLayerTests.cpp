// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// The generic hook layer (M2 P0): the renderer extension registry (H1), the capture observer
// registry (H6) and the log observer (H8). Empty = Bill's behaviour; registered = dispatch in
// registration order; a throwing extension never reaches the caller.

#include <VP-V/host/RendererExtension.h>
#include <VP-V/host/CaptureDeliveryHook.h>
#include <DebugLog.h>
#include "../../core/hub/ExtensionHub.h"

#include <stdexcept>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace HookLayerTest
{
	namespace
	{
		namespace RE = RendererExtension;

		std::vector<std::string>* g_log = nullptr;

		struct Recorder : RE::IRendererExtension
		{
			std::string name;
			double rateAdd = 0;
			bool throwOnQueue = false;
			bool throwOnFault = false;
			bool handleFrame = false;
			void* iface = nullptr;
			explicit Recorder(const char* n) : name(n) {}
			void OnQueue(const RE::QueueFacts& f) override
			{
				g_log->push_back(name + ":queue:" + std::to_string(f.seq));
				if (throwOnQueue) throw std::runtime_error("boom");
			}
			void OnLifecycle(RE::LifecycleFacts& f) override
			{
				g_log->push_back(name + ":life:" + std::to_string(static_cast<int>(f.kind)) + ":" + std::to_string(reinterpret_cast<intptr_t>(f.host)));
			}
			bool OnFrame(RE::FrameContext& f) override
			{
				g_log->push_back(name + ":frame:" + std::to_string(f.seq));
				return handleFrame;
			}
			double OnResolve(RE::Resolve, const RE::Context&, double v) override { g_log->push_back(name + ":rate"); return v + rateAdd; }
			void OnStatus(const RE::Context&, RE::StatusKind k, std::vector<std::string>& out, const char* w, const char* what) override
			{
				if (k == RE::StatusKind::WorkerFault)
				{
					g_log->push_back(name + ":fault:" + w + ":" + what);
					if (throwOnFault) throw std::runtime_error("fault boom");
				}
				else out.push_back(name);
			}
			void* Query(const char*) override { return iface; }
		};

		struct CaptureRecorder : ICaptureObserver
		{
			std::string name;
			bool throws = false;
			explicit CaptureRecorder(const char* n) : name(n) {}
			void OnCaptureFrame(const CaptureFrameFacts& f) override
			{
				g_log->push_back(name + ":frame:" + std::to_string(f.sequence));
				if (throws) throw 1;
			}
			void OnSourceFormatChange(const CaptureFrameFacts& f) override { g_log->push_back(name + ":format:" + std::to_string(f.width)); }
		};

		int g_observerCalls = 0;
		std::string g_observerText;
		void __cdecl LogSeen(int, const char* text) { ++g_observerCalls; g_observerText = text; }
		int g_sinkCalls = 0;
		std::string g_sinkText;
		void __cdecl SinkSeen(const char* text) { ++g_sinkCalls; g_sinkText = text; }

		struct SinkScope
		{
			SinkScope() { DebugLog::SetExternalSink(&SinkSeen); }
			~SinkScope() { DebugLog::SetExternalSink(nullptr); }
			SinkScope(const SinkScope&) = delete;
			SinkScope& operator=(const SinkScope&) = delete;
		};

		struct Scope
		{
			std::vector<std::string> log;
			Scope()
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				g_log = &log;
				RE::ResetForTesting();
				CaptureDeliveryHook::ResetForTesting();
				Vpv::CrashLogObserver::Set(nullptr);
			}
			~Scope()
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				RE::ResetForTesting();
				CaptureDeliveryHook::ResetForTesting();
				Vpv::CrashLogObserver::Set(nullptr);
				g_log = nullptr;
			}
			Scope(const Scope&) = delete;
			Scope& operator=(const Scope&) = delete;
		};
	}

	TEST_CLASS(HookLayerTests)
	{
	public:
		TEST_METHOD(RendererExtensionEmptyIsBillBehaviour)
		{
			Scope s;
			Assert::IsFalse(RE::Any());
			RE::Context ctx;
			Assert::AreEqual(23.976, RE::ResolveValue(RE::Resolve::SourceSignalRate, ctx, 23.976));
			Assert::IsTrue(RE::Query("x") == nullptr);
			std::vector<std::string> status;
			RE::Status(ctx, RE::StatusKind::Lines, status);
			RE::Queue(RE::QueueFacts());
			RE::LifecycleFacts life;
			RE::Notify(life);
			RE::FrameContext fc;
			Assert::IsFalse(RE::Frame(fc));
			Assert::AreEqual(0u, fc.requests);
			RE::IngressContext ic;
			RE::Ingress(ic);
			Assert::IsFalse(ic.drop);
			std::string reply;
			Assert::IsFalse(RE::Command(ctx, "m", "c", reply));
			Assert::IsTrue(status.empty());
			Assert::IsTrue(s.log.empty());
		}

		TEST_METHOD(RendererExtensionDispatchesInRegistrationOrder)
		{
			Scope s;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Recorder("a")));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Recorder("b")));
			RE::Register(nullptr);
			Assert::IsTrue(RE::Any());
			RE::QueueFacts f;
			f.seq = 7;
			RE::Queue(f);
			std::vector<std::string> status;
			RE::Status(RE::Context(), RE::StatusKind::Fallbacks, status);
			const std::vector<std::string> expected = { "a:queue:7", "b:queue:7" };
			Assert::IsTrue(expected == s.log);
			Assert::IsTrue((std::vector<std::string>{ "a", "b" }) == status);
		}

		TEST_METHOD(RendererExtensionFrameFirstHandlerStopsChain)
		{
			Scope s;
			Recorder* a = new Recorder("a"); a->handleFrame = true;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(a));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Recorder("b")));
			RE::FrameContext fc;
			fc.seq = 4;
			Assert::IsTrue(RE::Frame(fc));
			Assert::IsTrue((std::vector<std::string>{ "a:frame:4" }) == s.log);
		}

		TEST_METHOD(RendererExtensionHostKeyedLifecycle)
		{
			Scope s;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Recorder("a")));
			int hostA = 0, hostB = 0;
			RE::LifecycleFacts f;
			f.kind = RE::Lifecycle::GpuReleased;
			f.host = &hostA;
			RE::Notify(f);
			f.host = &hostB;
			RE::Notify(f);
			Assert::AreEqual<size_t>(2, s.log.size());
			Assert::AreEqual(std::string("a:life:1:") + std::to_string(reinterpret_cast<intptr_t>(&hostA)), s.log[0]);
			Assert::AreEqual(std::string("a:life:1:") + std::to_string(reinterpret_cast<intptr_t>(&hostB)), s.log[1]);
		}

		TEST_METHOD(RendererExtensionResolveChainsInOrder)
		{
			Scope s;
			Recorder* a = new Recorder("a"); a->rateAdd = 1.0;
			Recorder* b = new Recorder("b"); b->rateAdd = 10.0;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(a));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(b));
			Assert::AreEqual(111.0, RE::ResolveValue(RE::Resolve::DisplayRefreshRate, RE::Context(), 100.0));
			Assert::IsTrue((std::vector<std::string>{ "a:rate", "b:rate" }) == s.log);
		}

		TEST_METHOD(RendererExtensionThrowIsContainedAndReportedOnce)
		{
			Scope s;
			Recorder* a = new Recorder("a"); a->throwOnQueue = true;
			Recorder* b = new Recorder("b"); b->throwOnFault = true;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(a));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(b));
			RE::QueueFacts f;
			f.seq = 3;
			RE::Queue(f); // must not throw
			const std::vector<std::string> expected = {
				"a:queue:3", "a:fault:extension:boom", "b:fault:extension:boom",
				"b:queue:3" };
			// b's own throw from OnStatus(WorkerFault) is swallowed; b still receives the event.
			Assert::IsTrue(expected == s.log);
		}

		TEST_METHOD(RendererExtensionQueryReturnsFirstNonNull)
		{
			Scope s;
			int one = 1, two = 2;
			Recorder* a = new Recorder("a");
			Recorder* b = new Recorder("b"); b->iface = &one;
			Recorder* c = new Recorder("c"); c->iface = &two;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(a));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(b));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(c));
			Assert::IsTrue(RE::Query("iid") == &one);
		}

		TEST_METHOD(RendererExtensionResetRestoresEmpty)
		{
			Scope s;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Recorder("a")));
			Assert::IsTrue(RE::Any());
			RE::ResetForTesting();
			Assert::IsFalse(RE::Any());
			Assert::AreEqual(5.0, RE::ResolveValue(RE::Resolve::PresentClockRate, RE::Context(), 5.0));
		}

		TEST_METHOD(HubIsInertWithNoModulesAndKeysStateByHost)
		{
			Scope s;
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			hub.ResetModulesForTesting();
			Assert::AreEqual<size_t>(0, hub.ModuleCount());
			int hostA = 0, hostB = 0;
			RE::LifecycleFacts f;
			f.host = &hostA; f.kind = RE::Lifecycle::GpuCreated; hub.OnLifecycle(f);
			f.host = &hostB; hub.OnLifecycle(f);
			Assert::AreEqual<size_t>(2, hub.LiveHostCount());
			f.host = &hostA; f.kind = RE::Lifecycle::GpuReleased; hub.OnLifecycle(f);
			Assert::IsFalse(hub.HasHost(&hostA));
			Assert::IsTrue(hub.HasHost(&hostB)); // releasing A leaves B alone
			RE::FrameContext fc;
			Assert::IsFalse(hub.OnFrame(fc));
			Assert::AreEqual(7.0, hub.OnResolve(RE::Resolve::DisplayRefreshRate, RE::Context(), 7.0));
			Assert::IsTrue(hub.Query("x") == nullptr);
			hub.ResetModulesForTesting();
		}

		TEST_METHOD(HubFansOutToModulesInOrder)
		{
			Scope s;
			struct Mod : Vpv::Hub::ISkeletonModule
			{
				std::string n; double add;
				Mod(const char* name, double a) : n(name), add(a) {}
				const char* Name() const override { return n.c_str(); }
				void OnQueue(const RE::QueueFacts& f) override { if (g_log) g_log->push_back(n + ":queue:" + std::to_string(f.seq)); }
				double OnResolve(RE::Resolve, const RE::Context&, double v) override { return v + add; }
			};
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			hub.ResetModulesForTesting();
			hub.AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Mod("m1", 1.0)));
			hub.AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Mod("m2", 10.0)));
			RE::QueueFacts q; q.seq = 5;
			hub.OnQueue(q);
			Assert::IsTrue((std::vector<std::string>{ "m1:queue:5", "m2:queue:5" }) == s.log);
			Assert::AreEqual(111.0, hub.OnResolve(RE::Resolve::PresentClockRate, RE::Context(), 100.0));
			hub.ResetModulesForTesting();
		}

		TEST_METHOD(RegisteredHubWithNoModulesGivesBillResults)
		{
			Scope s;
			struct Fwd : RE::IRendererExtension
			{
				Vpv::Hub::ExtensionHub& h = Vpv::Hub::ExtensionHub::Instance();
				void OnLifecycle(RE::LifecycleFacts& f) override { h.OnLifecycle(f); }
				bool OnFrame(RE::FrameContext& c) override { return h.OnFrame(c); }
				double OnResolve(RE::Resolve k, const RE::Context& c, double v) override { return h.OnResolve(k, c, v); }
				void OnStatus(const RE::Context& c, RE::StatusKind k, std::vector<std::string>& l, const char* w, const char* x) override { h.OnStatus(c, k, l, w, x); }
				bool OnCommand(const RE::Context& c, const char* m, const char* cmd, std::string& r) override { return h.OnCommand(c, m, cmd, r); }
				void* Query(const char* i) override { return h.Query(i); }
			};
			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			int host = 0;
			Assert::AreEqual(59.94, RE::ResolveFor(RE::Resolve::PresentClockRate, &host, 59.94));
			Assert::AreEqual(std::string("heading"), RE::WithStatusLines(RE::StatusKind::Fallbacks, &host, "heading"));
			std::string reply;
			Assert::IsFalse(RE::CommandFor(&host, "m", "c", reply));
			Assert::IsTrue(reply.empty());
			Assert::IsTrue(RE::Query("x") == nullptr);
			RE::NotifyAfterRender(&host, 1, 1, 0, 0, true);
			RE::NotifyLifecycle(RE::Lifecycle::GpuCreated, &host);
			Assert::IsTrue(Vpv::Hub::ExtensionHub::Instance().HasHost(&host));
			RE::NotifyLifecycle(RE::Lifecycle::GpuReleased, &host);
			Assert::IsFalse(Vpv::Hub::ExtensionHub::Instance().HasHost(&host));
		}

		TEST_METHOD(HubModuleThrowDoesNotSkipLaterModules)
		{
			Scope s;
			struct Thrower : Vpv::Hub::ISkeletonModule
			{
				const char* Name() const override { return "thrower"; }
				void OnQueue(const RE::QueueFacts&) override { throw 1; }
				double OnResolve(RE::Resolve, const RE::Context&, double) override { throw 1; }
			};
			struct After : Vpv::Hub::ISkeletonModule
			{
				const char* Name() const override { return "after"; }
				void OnQueue(const RE::QueueFacts& f) override { if (g_log) g_log->push_back("after:queue:" + std::to_string(f.seq)); }
				double OnResolve(RE::Resolve, const RE::Context&, double v) override { return v + 1.0; }
			};
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			hub.ResetModulesForTesting();
			hub.AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Thrower()));
			hub.AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new After()));
			RE::QueueFacts q; q.seq = 2;
			hub.OnQueue(q);
			Assert::IsTrue((std::vector<std::string>{ "after:queue:2" }) == s.log);
			Assert::AreEqual(6.0, hub.OnResolve(RE::Resolve::DisplayRefreshRate, RE::Context(), 5.0));
			hub.ResetModulesForTesting();
		}

		TEST_METHOD(ScopeDestructorResetsExtensionHubModulesAndHostsBeforeClearingLog)
		{
			struct LeakedMod : Vpv::Hub::ISkeletonModule
			{
				const char* Name() const override { return "leaked_mod"; }
				void OnQueue(const RE::QueueFacts& f) override
				{
					if (g_log) g_log->push_back("leaked:queue:" + std::to_string(f.seq));
				}
			};
			Vpv::Hub::ExtensionHub& hub = Vpv::Hub::ExtensionHub::Instance();
			{
				Scope s;
				hub.AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new LeakedMod()));
				int stackHost = 0;
				RE::LifecycleFacts life;
				life.host = &stackHost;
				life.kind = RE::Lifecycle::GpuCreated;
				hub.OnLifecycle(life);
				Assert::AreEqual<size_t>(1, hub.ModuleCount());
				Assert::AreEqual<size_t>(1, hub.LiveHostCount());
				// Intentionally exit Scope without manual ResetModulesForTesting().
			}
			Assert::AreEqual<size_t>(0, hub.ModuleCount(), L"~Scope must clear ExtensionHub modules before nulling g_log");
			Assert::AreEqual<size_t>(0, hub.LiveHostCount(), L"~Scope must clear ExtensionHub live hosts before stack unwind");
			RE::QueueFacts q;
			q.seq = 99;
			hub.OnQueue(q); // must not crash with null g_log
		}

		TEST_METHOD(CaptureObserverEmptyIsNoCall)
		{
			Scope s;
			Assert::IsFalse(CaptureDeliveryHook::Any());
			CaptureDeliveryHook::Frame(CaptureFrameFacts());
			CaptureDeliveryHook::FormatChange(CaptureFrameFacts());
			Assert::IsTrue(s.log.empty());
		}

		TEST_METHOD(CaptureObserverDispatchOrderAndContainment)
		{
			Scope s;
			CaptureRecorder* a = new CaptureRecorder("a"); a->throws = true;
			CaptureDeliveryHook::Register(std::unique_ptr<ICaptureObserver>(a));
			CaptureDeliveryHook::Register(std::unique_ptr<ICaptureObserver>(new CaptureRecorder("b")));
			CaptureDeliveryHook::Register(nullptr);
			Assert::IsTrue(CaptureDeliveryHook::Any());
			CaptureFrameFacts f;
			f.sequence = 9;
			f.width = 1920;
			CaptureDeliveryHook::Frame(f); // a throws; must not escape, b still runs
			CaptureDeliveryHook::FormatChange(f);
			const std::vector<std::string> expected = { "a:frame:9", "b:frame:9", "a:format:1920", "b:format:1920" };
			Assert::IsTrue(expected == s.log);
			CaptureDeliveryHook::ResetForTesting();
			Assert::IsFalse(CaptureDeliveryHook::Any());
		}

		TEST_METHOD(LogObserverIsCalledAfterTheSinkAndNullIsNothing)
		{
			Scope s;
			g_observerCalls = 0;
			g_observerText.clear();
			DebugLog::Log("hook layer %d", 1);
			Assert::AreEqual(0, g_observerCalls);
			Vpv::CrashLogObserver::Set(&LogSeen);
			DebugLog::Log("hook layer %d", 2);
			Assert::AreEqual(1, g_observerCalls);
			Assert::AreEqual(std::string("hook layer 2"), g_observerText);
			Vpv::CrashLogObserver::Set(nullptr);
			DebugLog::Log("hook layer %d", 3);
			Assert::AreEqual(1, g_observerCalls);
		}

		// P-BILL-3 C5 (red): Bill's sink gate comes back verbatim behind `if (!observer)`; the pair must equal the old
		// combined gate. With a sink, Bill's path forwards each line once, observer or not; an installed observer sees
		// each line once too, also without a sink (file logging is off in this test DLL); with neither, nothing is
		// called. Control: the sink-only step is Bill's own behaviour.
		TEST_METHOD(LogSinkAndObserverEachGetTheLineOnce)
		{
			Scope s;
			g_observerCalls = 0;
			g_observerText.clear();
			g_sinkCalls = 0;
			g_sinkText.clear();
			{
				SinkScope sink;
				DebugLog::Log("hook layer sink %d", 1);
				Assert::AreEqual(1, g_sinkCalls, L"control: Bill's sink gets the line");
				Assert::AreEqual(std::string("hook layer sink 1"), g_sinkText);
				Assert::AreEqual(0, g_observerCalls, L"no observer installed");
				Vpv::CrashLogObserver::Set(&LogSeen);
				DebugLog::Log("hook layer sink %d", 2);
				Assert::AreEqual(2, g_sinkCalls, L"sink and observer: the sink still gets the line once");
				Assert::AreEqual(1, g_observerCalls, L"sink and observer: the observer gets it once");
				Assert::AreEqual(std::string("hook layer sink 2"), g_sinkText);
				Assert::AreEqual(std::string("hook layer sink 2"), g_observerText);
			}
			DebugLog::Log("hook layer sink %d", 3);
			Assert::AreEqual(2, g_sinkCalls, L"the sink is gone");
			Assert::AreEqual(2, g_observerCalls, L"observer alone: the line is still formatted for it");
			Assert::AreEqual(std::string("hook layer sink 3"), g_observerText);
			Vpv::CrashLogObserver::Set(nullptr);
			DebugLog::Log("hook layer sink %d", 4);
			Assert::AreEqual(2, g_sinkCalls, L"neither: Bill's early return");
			Assert::AreEqual(2, g_observerCalls, L"neither: no observer call");
		}
	};
}
