// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P10-2: the input.capture hub module routes each hook to the renderer registered under the hook's host, and to
// nobody else; with no renderer registered it leaves the host's own code to run. CPU only, fake hosts.
#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/input/capture/CaptureExtension.h>
#include <VP-V/modules/input/capture/CaptureHost.h>
#include <libplacebo/colorspace.h>
#include <libplacebo/gpu.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <fstream>
#include <stdexcept>
#include <string>
#include <memory>
#include <thread>
#include <vector>
#include <VP-V/tests/SettingsTestSupport.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		namespace RE = RendererExtension;

		struct Counts
		{
			int settings = 0, release = 0, convert = 0, publish = 0, entrance = 0;
			std::vector<FallbackCatalog::Decision> fallbacks;
		};

		class FakeHost : public Vpv::Capture::ICaptureHost
		{
		public:
			FakeHost(Counts& c, bool handles) : c_(c), handles_(handles) {}
			void ApplySettings() override { ++c_.settings; }
			void ReleaseGpu() override { ++c_.release; }
			void OnEntrance() override { ++c_.entrance; }
			bool Convert(RE::ConvertContext&) override { ++c_.convert; return handles_; }
			void AfterPublish(RE::PublishView&) override { ++c_.publish; }
			void SyncFallback(const FallbackCatalog::Decision& d) override { c_.fallbacks.push_back(d); }

		private:
			Counts& c_;
			bool handles_;
		};

		RE::FrameContext ContextFor(const void* host)
		{
			RE::FrameContext c;
			c.host = host;
			return c;
		}

		// The hub as production registers it (one forwarding extension), emptied around each hub test.
		struct HubScope
		{
			struct Fwd : RE::IRendererExtension
			{
				bool OnFrame(RE::FrameContext& c) override { return Vpv::Hub::ExtensionHub::Instance().OnFrame(c); }
			};
			HubScope()
			{
				RE::ResetForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			}
			~HubScope()
			{
				RE::ResetForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
		};

		// An observer of converted frames: records the calls, never takes the frame.
		struct Observer : Vpv::Hub::ISkeletonModule
		{
			int* converts; int* publishes;
			Observer(int* c, int* p) : converts(c), publishes(p) {}
			const char* Name() const override { return "observer"; }
			bool OnConvertedFrame(RE::FrameContext&, RE::ConvertContext&) override { ++*converts; return false; }
			void OnAfterPublish(RE::FrameContext&, RE::PublishView&) override { ++*publishes; }
		};

		// A module whose convert throws (contained by the hub).
		struct Thrower : Vpv::Hub::ISkeletonModule
		{
			const char* Name() const override { return "thrower"; }
			bool OnConvertedFrame(RE::FrameContext&, RE::ConvertContext&) override { throw std::runtime_error("boom"); }
		};

		// A capture host whose route fails with a text (as CaptureConvert does when a route throws).
		class FailingHost : public Vpv::Capture::ICaptureHost
		{
		public:
			void ApplySettings() override {}
			void ReleaseGpu() override {}
			bool Convert(RE::ConvertContext& cc) override { if (cc.error) *cc.error = "frame conversion failed"; return true; }
			void AfterPublish(RE::PublishView&) override {}
			void SyncFallback(const FallbackCatalog::Decision&) override {}
		};

		// W6 fix A3 R2: a fake renderer Impl for the GpuReleased path (CaptureImplHost::ReleaseGpu -> CaptureReleaseGpu, then
		// the moved VP-V releases). Every release records its name in true call order and verifies non-null pl_gpu propagation.
		struct ReleaseLog { std::vector<std::string> calls; std::vector<pl_gpu> gpus; };
		struct FakeDispatch { ReleaseLog* log = nullptr; int unused = 0; };
		void pl_dispatch_destroy(FakeDispatch** d)
		{
			if (d && *d)
			{
				if ((*d)->log)
					(*d)->log->calls.push_back("rebaseDispatch");
				(*d)->unused = 1;
				*d = nullptr;
			}
		}   // found by ADL from CaptureImplHost::ReleaseGpu
		struct FakeGpuOwner
		{
			ReleaseLog* log = nullptr; const char* name = "";
			void Release() { log->calls.push_back(name); }
			void Release(pl_gpu g) { log->calls.push_back(name); log->gpus.push_back(g); }
			void ReleaseDevice(pl_gpu g) { log->calls.push_back(name); log->gpus.push_back(g); }
			void ReleaseGpu(pl_gpu g) { log->calls.push_back(name); log->gpus.push_back(g); }
		};
		struct FakeD3d { pl_gpu gpu = reinterpret_cast<pl_gpu>(uintptr_t(0x1234)); };
		struct FakeImpl
		{
			ReleaseLog log;
			FakeD3d device;
			FakeD3d* d3d11 = &device;
			FakeDispatch dispatchObject{ &log, 0 };
			FakeDispatch* rebaseDispatch = &dispatchObject;
			FakeGpuOwner motionEngineBudgetAdapter{ &log, "motionEngineBudgetAdapter" }, adaptiveDownscale{ &log, "adaptiveDownscale" },
				sourceRebase{ &log, "sourceRebase" }, tdHost{ &log, "tdHost" }, debander{ &log, "debander" }, detailPulse{ &log, "detailPulse" },
				textureRestore{ &log, "textureRestore" }, entrance{ &log, "entrance" }, crossfadeMixer{ &log, "crossfadeMixer" },
				entranceSpans{ &log, "entranceSpans" }, extendedRangeHooks{ &log, "extendedRangeHooks" },
				calibrationHost{ &log, "calibrationHost" }, outputFinish{ &log, "outputFinish" };
			struct { struct { FakeGpuOwner sourceMonitor; } sourceAnalysis; } vpv{ { { &log, "sourceMonitor" } } };
			pl_tex lastPreCompPictureTex = nullptr;
			pl_gpu lastPreCompPictureGpu = nullptr;
			bool lastPreCompPictureValid = false;
			pl_rect2df lastPreCompTargetCrop{};
			pl_color_repr lastPreCompTargetRepr{};
			bool lastPreCompTargetValid = false;
			void ReleaseDejudder() { log.calls.push_back("ReleaseDejudder"); }
			void CaptureReleaseGpu() { log.calls.push_back("CaptureReleaseGpu"); }
			void CaptureApplySettings() { log.calls.push_back("CaptureApplySettings"); }
			bool CaptureConvert(RE::ConvertContext&) { return false; }
			void CaptureAfterPublish(RE::PublishView&) {}
			void SyncFallback(const FallbackCatalog::Decision&) {}
			void PlanMotionProducer() {}
			bool dispatchDestroyed() const { return rebaseDispatch == nullptr; }
		};
		// The order RetireOutput listed them in at 57f9a545a (LibplaceboVideoRenderer.cpp 6391-6397, line 6395 = rebaseDispatch).
		const std::vector<std::string> kVpReleaseOrder = { "ReleaseDejudder", "motionEngineBudgetAdapter", "adaptiveDownscale",
			"sourceRebase", "sourceMonitor", "tdHost", "debander", "detailPulse", "textureRestore", "entrance", "crossfadeMixer", "entranceSpans",
			"rebaseDispatch", "extendedRangeHooks", "calibrationHost", "outputFinish" };

		// The hub with lifecycle forwarding (production's forwarder passes every hook to the hub).
		struct LifecycleHubScope
		{
			struct Fwd : RE::IRendererExtension
			{
				void OnLifecycle(RE::LifecycleFacts& f) override { Vpv::Hub::ExtensionHub::Instance().OnLifecycle(f); }
			};
			LifecycleHubScope()
			{
				RE::ResetForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Vpv::Capture::CaptureExtension()));
			}
			~LifecycleHubScope()
			{
				RE::ResetForTesting();
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
		};
	}
}

// CaptureImplHost<FakeImpl>::OnEntrance calls FakeImpl::PlanMotionProducer() directly.

namespace VideoProcessorTest
{
	TEST_CLASS(CaptureExtensionTests)
	{
	public:
		// W6 fix A3 R2 (owner OD 11-29 ~10:45): the 15 VP-V releases, moved out of RetireOutput, keep their own order
		// (line 6395, rebaseDispatch, included). Derived bar: the list at 57f9a545a, verbatim. No device: nothing runs.
		TEST_METHOD(VpDeviceReleasesKeepTheirOrder)
		{
			FakeImpl impl;
			Vpv::Capture::MakeCaptureHost(impl)->ReleaseGpu();
			std::vector<std::string> got = impl.log.calls;
			Assert::AreEqual(std::string("CaptureReleaseGpu"), got.front(), L"capture's own release first");
			got.erase(got.begin());
			Assert::AreEqual(kVpReleaseOrder.size(), got.size(), L"sixteen releases");
			for (size_t k = 0; k < got.size(); ++k)
				Assert::AreEqual(kVpReleaseOrder[k], got[k], (L"release " + std::to_wstring(k)).c_str());
			Assert::IsTrue(impl.dispatchDestroyed(), L"rebaseDispatch was destroyed in call order");
			Assert::IsFalse(impl.log.gpus.empty(), L"gpu-taking releases received pl_gpu");
			for (pl_gpu seen : impl.log.gpus)
				Assert::IsTrue(seen == impl.device.gpu && seen != nullptr, L"every pl_gpu-taking release receives non-null impl.d3d11->gpu");

			// Negative control / null-dispatch branch: d3d11 valid with rebaseDispatch == nullptr runs the other 14 releases without crashing.
			FakeImpl noDispatch;
			noDispatch.rebaseDispatch = nullptr;
			Vpv::Capture::MakeCaptureHost(noDispatch)->ReleaseGpu();
			Assert::AreEqual(kVpReleaseOrder.size(), noDispatch.log.calls.size(), L"CaptureReleaseGpu + 14 non-dispatch releases");
			Assert::IsTrue(std::find(noDispatch.log.calls.begin(), noDispatch.log.calls.end(), std::string("rebaseDispatch")) == noDispatch.log.calls.end());

			FakeImpl none;
			none.d3d11 = nullptr;
			Vpv::Capture::MakeCaptureHost(none)->ReleaseGpu();
			Assert::IsTrue(none.log.calls.size() == 1 && none.log.calls[0] == "CaptureReleaseGpu" && !none.dispatchDestroyed(), L"without a device only capture's own release runs (RetireOutput's if (d3d11))");
		}

		// W6 fix A3 R2: teardown after a live pathway switch, in BOTH directions: the renderer's existing GpuReleased notice
		// reaches the capture binding, which releases capture's own GPU items, then the 15 VP-V releases in order. The
		// release runs in Original exactly as in VP-V (it is not gated off: a VP-V -> Original switch can leave GPU memory).
		TEST_METHOD(TeardownAfterALivePathwaySwitchReleasesInBothPathways)
		{
			for (int endOriginal = 0; endOriginal < 2; ++endOriginal)
			{
				FakeImpl impl;
				{
					LifecycleHubScope hub;
					Vpv::Capture::HostBinding bind(&impl, Vpv::Capture::MakeCaptureHost(impl));
					Assert::IsTrue(bind.Registered());
					RE::NotifyLifecycle(RE::Lifecycle::SettingsApplied, &impl, nullptr, nullptr, nullptr, nullptr, endOriginal ? 0 : 1);
					RE::NotifyLifecycle(RE::Lifecycle::SettingsApplied, &impl, nullptr, nullptr, nullptr, nullptr, endOriginal ? 1 : 0);   // the live switch
					Assert::AreEqual(endOriginal != 0, Vpv::Hub::ExtensionHub::Instance().OriginalPathway(&impl), L"the switch was recorded");
					impl.log.calls.clear();
					impl.log.gpus.clear();
					RE::NotifyLifecycle(RE::Lifecycle::GpuReleased, &impl);   // RetireOutput's notice (LibplaceboVideoRenderer.cpp)
				}
				std::vector<std::string> expected = { "CaptureReleaseGpu" };
				expected.insert(expected.end(), kVpReleaseOrder.begin(), kVpReleaseOrder.end());
				const std::vector<std::string>& got = impl.log.calls;
				Assert::AreEqual(expected.size(), got.size(), endOriginal ? L"Original: all releases ran" : L"VP-V: all releases ran");
				for (size_t k = 0; k < got.size(); ++k)
					Assert::AreEqual(expected[k], got[k], (std::wstring(endOriginal ? L"Original " : L"VP-V ") + std::to_wstring(k)).c_str());
				for (pl_gpu seen : impl.log.gpus)
					Assert::IsTrue(seen == impl.device.gpu && seen != nullptr, L"non-null pl_gpu passed in both pathways");
			}
		}
		TEST_METHOD(NoRegisteredRendererLeavesTheHostCode)
		{
			Vpv::Capture::CaptureExtension module;
			int key = 0;
			RE::FrameContext c = ContextFor(&key);
			RE::ConvertContext cc;
			Assert::IsFalse(module.OnConvertedFrame(c, cc), L"not handled: the host's formatter runs");
			RE::PublishView pv;
			module.OnAfterPublish(c, pv);   // nothing to reach, no crash
			RE::LifecycleFacts f;
			f.host = &key;
			f.kind = RE::Lifecycle::GpuReleased;
			module.OnLifecycle(f);
		}

		TEST_METHOD(EachHookReachesOnlyItsOwnRenderer)
		{
			Vpv::Capture::CaptureExtension module;
			int keyA = 0, keyB = 0;
			Counts a, b;
			const size_t before = Vpv::Capture::BoundHosts();
			{
				Vpv::Capture::HostBinding bindA(&keyA, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(a, true)));
				Vpv::Capture::HostBinding bindB(&keyB, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(b, false)));
				Assert::IsTrue(bindA.Registered() && bindB.Registered());
				Assert::AreEqual(before + 2, Vpv::Capture::BoundHosts());

				RE::FrameContext cA = ContextFor(&keyA), cB = ContextFor(&keyB);
				RE::ConvertContext cc;
				Assert::IsTrue(module.OnConvertedFrame(cA, cc), L"A's route handled");
				Assert::IsFalse(module.OnConvertedFrame(cB, cc), L"B's route declined: B's host formatter runs");
				RE::PublishView pv;
				module.OnAfterPublish(cA, pv);
				cA.phase = RE::FramePhase::Entrance;
				Assert::IsFalse(module.OnFrame(cA), L"Entrance phase observes without taking over");

				RE::LifecycleFacts f;
				f.host = &keyB;
				f.kind = RE::Lifecycle::SettingsApplied;
				module.OnLifecycle(f);
				f.kind = RE::Lifecycle::GpuReleased;
				module.OnLifecycle(f);
				f.kind = RE::Lifecycle::GpuCreated;   // not served
				module.OnLifecycle(f);

				Assert::AreEqual(1, a.convert); Assert::AreEqual(1, a.publish); Assert::AreEqual(0, a.settings); Assert::AreEqual(0, a.release); Assert::AreEqual(1, a.entrance);
				Assert::AreEqual(1, b.convert); Assert::AreEqual(0, b.publish); Assert::AreEqual(1, b.settings); Assert::AreEqual(1, b.release); Assert::AreEqual(0, b.entrance);
			}
			Assert::AreEqual(before, Vpv::Capture::BoundHosts(), L"both bindings removed with their members");
			RE::FrameContext cA = ContextFor(&keyA);
			RE::ConvertContext cc;
			Assert::IsFalse(module.OnConvertedFrame(cA, cc), L"a removed renderer is never reached again");
			cA.phase = RE::FramePhase::Entrance;
			Assert::IsFalse(module.OnFrame(cA));
			Assert::AreEqual(1, a.convert);
			Assert::AreEqual(1, a.entrance);
		}

		TEST_METHOD(ARetiredRendererNeverReachesItsReplacement)
		{
			// The replacement may register while the retiring renderer's binding is still alive (another key):
			// each keeps its own state; removing the old one leaves the new one reachable.
			Vpv::Capture::CaptureExtension module;
			int oldKey = 0, newKey = 0;
			Counts o, n;
			std::unique_ptr<Vpv::Capture::HostBinding> oldBind(new Vpv::Capture::HostBinding(&oldKey,
				std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(o, true))));
			Vpv::Capture::HostBinding newBind(&newKey, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(n, true)));
			oldBind.reset();
			RE::LifecycleFacts f;
			f.host = &oldKey;
			f.kind = RE::Lifecycle::GpuReleased;
			module.OnLifecycle(f);
			Assert::AreEqual(0, n.release, L"the old renderer's release does not reach the new one");
			RE::FrameContext c = ContextFor(&newKey);
			RE::ConvertContext cc;
			Assert::IsTrue(module.OnConvertedFrame(c, cc));
			Assert::AreEqual(1, n.convert);
		}

		TEST_METHOD(AFullBindingTableEngagesTheVisibleFallback)
		{
			// No silent fallbacks: a renderer that finds no free slot raises FallbackCatalog::CaptureUnbound on its own
			// "Fallbacks engaged"; the registered ones raise nothing.
			std::vector<std::unique_ptr<Vpv::Capture::HostBinding>> bindings;
			std::vector<Counts> counts(64);
			std::vector<int> keys(64);
			size_t failed = counts.size();
			for (size_t i = 0; i < counts.size(); ++i)
			{
				bindings.emplace_back(new Vpv::Capture::HostBinding(&keys[i],
					std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(counts[i], true))));
				if (!bindings.back()->Registered())
				{
					failed = i;
					break;
				}
			}
			Assert::IsTrue(failed < counts.size(), L"the table is bounded");
			for (size_t i = 0; i < failed; ++i)
				Assert::IsTrue(counts[i].fallbacks.empty(), L"registered: no entry");
			Assert::AreEqual<size_t>(1, counts[failed].fallbacks.size());
			Assert::IsTrue(counts[failed].fallbacks[0].engaged);
			Assert::AreEqual(std::string("capture extension"), counts[failed].fallbacks[0].id);

			// TEST-M-01: OverflowTable still delivers OnFrame(Entrance) + OnLifecycle(GpuReleased) to the 17th
			// unbound host (preventing rebaseWarmup UAF), while keeping capture routes off (negative control).
			Vpv::Capture::CaptureExtension module;
			RE::FrameContext overflowFc = ContextFor(&keys[failed]);
			overflowFc.phase = RE::FramePhase::Entrance;
			Assert::IsFalse(module.OnFrame(overflowFc));
			RE::LifecycleFacts overflowLife;
			overflowLife.host = &keys[failed];
			overflowLife.kind = RE::Lifecycle::GpuReleased;
			module.OnLifecycle(overflowLife);
			// Negative controls: SettingsApplied & Convert must stay inert on the overflow host.
			overflowLife.kind = RE::Lifecycle::SettingsApplied;
			module.OnLifecycle(overflowLife);
			RE::ConvertContext overflowCc;
			Assert::IsFalse(module.OnConvertedFrame(overflowFc, overflowCc),
				L"overflow host must keep capture conversion route off");
			Assert::AreEqual(1, counts[failed].entrance, L"overflow host receives OnEntrance()");
			Assert::AreEqual(1, counts[failed].release, L"overflow host receives ReleaseGpu()");
			Assert::AreEqual(0, counts[failed].settings, L"negative control: overflow host must not receive ApplySettings()");
			Assert::AreEqual(0, counts[failed].convert, L"negative control: overflow host must not receive Convert()");

			bindings.clear();
			// Post-teardown negative control: ~HostBinding() erased the overflow entry; no further calls reach it.
			Assert::IsFalse(module.OnFrame(overflowFc));
			overflowLife.kind = RE::Lifecycle::GpuReleased;
			module.OnLifecycle(overflowLife);
			Assert::AreEqual(1, counts[failed].entrance, L"erased overflow host must receive 0 calls after teardown");
			Assert::AreEqual(1, counts[failed].release, L"erased overflow host must receive 0 calls after teardown");

			int again = 0;
			Counts c;
			Vpv::Capture::HostBinding fresh(&again, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(c, true)));
			Assert::IsTrue(fresh.Registered(), L"slots come back with their bindings");
		}

		TEST_METHOD(ConversionThreadDeliveringWhileBindingsComeAndGo)
		{
			// The conversion thread looks its renderer up on every frame while other renderers' bindings are
			// created and removed (doc 59 section 5.3 lifetime test, CPU form).
			// AUDIT-R2 F2 race fix (rule 28: test-only, no assertion weakened; the assertions are the same plus
			// Registered). Before: the churn loop could finish and stop.store(true) before the conversion thread ran
			// once (c.convert stayed 0, so IsTrue(c.convert > 0) failed ~2 in 5 under load), and c.convert was a plain int
			// written by the conversion thread and read by the test thread. After: the host counts convert calls in a
			// std::atomic, and the churn starts only after the conversion thread has delivered its first frame.
			struct AtomicHost : Vpv::Capture::ICaptureHost
			{
				std::atomic<int> converts{ 0 };
				void ApplySettings() override {}
				void ReleaseGpu() override {}
				bool Convert(RE::ConvertContext&) override { converts.fetch_add(1); return true; }
				void AfterPublish(RE::PublishView&) override {}
				void SyncFallback(const FallbackCatalog::Decision&) override {}
			};
			Vpv::Capture::CaptureExtension module;
			int key = 0;
			AtomicHost* host = new AtomicHost();
			Vpv::Capture::HostBinding bind(&key, std::unique_ptr<Vpv::Capture::ICaptureHost>(host));
			Assert::IsTrue(bind.Registered(), L"the live renderer's binding is registered");
			std::atomic<bool> stop{ false };
			std::atomic<int> misses{ 0 };
			struct WorkerJoinGuard
			{
				std::atomic<bool>& stopFlag;
				std::thread th;
				~WorkerJoinGuard()
				{
					stopFlag.store(true, std::memory_order_release);
					if (th.joinable()) th.join();
				}
			} workerGuard{ stop };
			workerGuard.th = std::thread([&]
			{
				RE::FrameContext ctx = ContextFor(&key);
				RE::ConvertContext cc;
				while (!stop.load(std::memory_order_acquire))
					if (!module.OnConvertedFrame(ctx, cc))
						misses.fetch_add(1);
			});
			// Start handshake: the churn below begins only once the conversion thread is delivering.
			const auto startDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (host->converts.load() == 0 && std::chrono::steady_clock::now() < startDeadline)
				std::this_thread::yield();
			Assert::IsTrue(host->converts.load() > 0, L"conversion thread must deliver before churn starts");
			std::vector<int> others(8);
			for (int i = 0; i < 20000; ++i)
			{
				Counts unused;
				Vpv::Capture::HostBinding transient(&others[i % others.size()],
					std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(unused, false)));
			}
			stop.store(true, std::memory_order_release);
			workerGuard.th.join();
			Assert::AreEqual(0, misses.load(), L"the live renderer is found on every frame");
			Assert::IsTrue(host->converts.load() > 0, L"the conversion thread delivered frames");
			Assert::IsTrue(bind.Registered(), L"the live binding survives the churn");
			int unregisteredKey = 0;
			RE::ConvertContext unregCc;
			Assert::IsFalse(module.OnConvertedFrame(ContextFor(&unregisteredKey), unregCc),
				L"negative control: unregistered host must not be handled");
		}

		// Audit F2: Convert is first-wins. An observer registered AFTER capture never sees a frame capture takes; one
		// registered BEFORE it (returning false) does, and capture still takes the frame; AfterPublish reaches both.
		TEST_METHOD(ConvertIsFirstWinsSoObserversUseAfterPublishOrComeFirst)
		{
			int key = 0;
			Counts c;
			Vpv::Capture::HostBinding bind(&key, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(c, true)));
			int afterConverts = 0, afterPublishes = 0, beforeConverts = 0, beforePublishes = 0;
			{
				HubScope hub;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Vpv::Capture::CaptureExtension()));
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Observer(&afterConverts, &afterPublishes)));
				RE::ConvertContext cc;
				Assert::IsTrue(RE::OnConvertedFrame(&key, cc), L"capture takes the frame");
				RE::PublishView pv;
				RE::AfterPublish(&key, pv);
			}
			Assert::AreEqual(0, afterConverts, L"an observer after capture is skipped for taken frames");
			Assert::AreEqual(1, afterPublishes, L"AfterPublish fans out to it");
			{
				HubScope hub;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Observer(&beforeConverts, &beforePublishes)));
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Vpv::Capture::CaptureExtension()));
				RE::ConvertContext cc;
				Assert::IsTrue(RE::OnConvertedFrame(&key, cc), L"capture still takes the frame");
				// Negative control: before AfterPublish runs, neither the before-observer nor the second publish has fired.
				Assert::AreEqual(0, beforePublishes, L"observer publish count stays 0 until AfterPublish");
				Assert::AreEqual(1, c.publish, L"host publish count stays at 1 until second AfterPublish");
				RE::PublishView pv;
				RE::AfterPublish(&key, pv);
			}
			Assert::AreEqual(1, beforeConverts, L"an observer before capture sees the frame");
			Assert::AreEqual(1, beforePublishes, L"AfterPublish reaches an observer registered before capture");
			Assert::AreEqual(2, c.convert);
			Assert::AreEqual(2, c.publish, L"host receives AfterPublish on both hubs");
		}

		// Audit F3: a handled frame's error text survives the hub, and the host's rethrow fails it with that text; a
		// THROW instead would be contained by the hub and read as "not handled" (the host formatter would run), which
		// is why CaptureConvert catches its own errors.
		TEST_METHOD(ConvertErrorReachesTheHostAndIsRethrownWithTheSameText)
		{
			int key = 0;
			Vpv::Capture::HostBinding bind(&key, std::unique_ptr<Vpv::Capture::ICaptureHost>(new FailingHost()));
			HubScope hub;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Vpv::Capture::CaptureExtension()));
			std::string error, caught;
			try
			{
				RE::ConvertContext cc;
				cc.error = &error;
				// The renderer's two lines (ConversionLoop), as written there.
				if (RE::OnConvertedFrame(&key, cc)) { if (!error.empty()) throw std::runtime_error(error); }
				else Assert::Fail(L"the route was handled");
			}
			catch (const std::exception& e)
			{
				caught = e.what();
			}
			Assert::AreEqual(std::string("frame conversion failed"), caught);

			Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new Thrower()));
			RE::ConvertContext cc;
			Assert::IsFalse(RE::OnConvertedFrame(&key, cc), L"a throw is contained: not handled");
		}

		// Phase 1b (SCO-S-3): verify MakeCaptureOnlyHost releases ONLY capture GPU resources while
		// VpvHostTeardown::ReleasePostWorkerHostGpu releases all 15 tracked post-worker host GPU subsystems
		// in exact RetireOutput order (with null-d3d11 and null-dispatch negative controls), and verify
		// LvrHostTeardown.cpp + CoreSegments.inl wire both GpuReleased demand withdrawal and live
		// VP-V -> Original two-phase teardown (PathwaySwitchOriginal before SettingsApplied,
		// PathwaySwitchOriginalPostWorker after SettingsApplied).
		TEST_METHOD(Phase1bCentralizedTeardownClosesLiveOriginalAndDeviceResetLeaks)
		{
			// 1. Stage 2 capture-only host runs ONLY CaptureReleaseGpu (no duplicated Stage 3 releases).
			FakeImpl captureOnly;
			Vpv::Capture::MakeCaptureOnlyHost(captureOnly)->ReleaseGpu();
			Assert::AreEqual(size_t(1), captureOnly.log.calls.size(), L"MakeCaptureOnlyHost releases capture only");
			Assert::AreEqual(std::string("CaptureReleaseGpu"), captureOnly.log.calls[0]);
			Assert::IsFalse(captureOnly.dispatchDestroyed(), L"Stage 2 capture-only must not touch Stage 3 rebaseDispatch");

			// 2. Stage 3 ReleasePostWorkerHostGpu releases all 16 host GPU subsystems in exact RetireOutput order.
			FakeImpl stage3;
			VpvHostTeardown::ReleasePostWorkerHostGpu(stage3);
			Assert::AreEqual(kVpReleaseOrder.size(), stage3.log.calls.size(), L"Stage 3 releases all 16 host GPU items");
			for (size_t k = 0; k < kVpReleaseOrder.size(); ++k)
				Assert::AreEqual(kVpReleaseOrder[k], stage3.log.calls[k], (L"Stage 3 order index " + std::to_wstring(k)).c_str());
			Assert::IsTrue(stage3.dispatchDestroyed(), L"Stage 3 destroys rebaseDispatch");

			// Negative controls: null d3d11 or null d3d11->gpu skips all 15 GPU releases; null rebaseDispatch skips only rebaseDispatch.
			FakeImpl noDevice;
			noDevice.d3d11 = nullptr;
			VpvHostTeardown::ReleasePostWorkerHostGpu(noDevice);
			Assert::AreEqual(size_t(0), noDevice.log.calls.size(), L"null d3d11 must perform zero GPU releases");

			FakeImpl noGpu;
			noGpu.device.gpu = nullptr;
			VpvHostTeardown::ReleasePostWorkerHostGpu(noGpu);
			Assert::AreEqual(size_t(0), noGpu.log.calls.size(), L"null d3d11->gpu must perform zero GPU releases");

			FakeImpl noDispatch;
			noDispatch.rebaseDispatch = nullptr;
			VpvHostTeardown::ReleasePostWorkerHostGpu(noDispatch);
			Assert::AreEqual(kVpReleaseOrder.size() - 1, noDispatch.log.calls.size(), L"null rebaseDispatch skips only rebaseDispatch");

			// 3. Authoritative 7-stage teardown table & CoreSegments.inl Phase 1b live Original wiring.
			auto stripCr = [](std::string s) {
				s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
				return s;
			};
			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string teardown = stripCr(SettingsTestSupport::ReadFile(root + "src\\VP-V\\host\\LvrHostTeardown.cpp"));
			const std::string core = stripCr(SettingsTestSupport::ReadFile(root + "src\\VP-V\\segments\\CoreSegments.inl"));
			Assert::IsFalse(teardown.empty(), L"LvrHostTeardown.cpp readable");
			Assert::IsFalse(core.empty(), L"CoreSegments.inl readable");

			auto sliceBetween = [](const std::string& src, const char* startTok, const char* endTok) -> std::string {
				const size_t a = src.find(startTok);
				if (a == std::string::npos) return {};
				const size_t b = endTok ? src.find(endTok, a + 1) : src.size();
				if (b == std::string::npos || b <= a) return {};
				return src.substr(a, b - a);
			};

			// Stage 0 GpuReleased withdraws both scene-seam and HDR-inference demands.
			const std::string gpuRelBlock = sliceBetween(teardown,
				"if (ctx.reason == TeardownReason::GpuReleased)",
				"if (ctx.reason == TeardownReason::PathwaySwitchOriginal)");
			Assert::IsFalse(gpuRelBlock.empty(), L"Stage 0 GpuReleased & PathwaySwitchOriginal blocks present");
			Assert::IsTrue(gpuRelBlock.find("ClearSceneSeamDemand(") != std::string::npos &&
				gpuRelBlock.find("HdrInference::SyncSceneDemand(s, false)") != std::string::npos,
				L"Phase 1b: Stage 0 GpuReleased withdraws both scene-seam and HDR-inference demands");

			// Stage 3 PathwaySwitchOriginalPostWorker branch releases capture GPU + VectorEngine producer before ReleasePostWorkerHostGpu.
			const std::string stage3Fn = sliceBetween(teardown,
				"void Stage3_PostWorkerHostGpu(TeardownContext& ctx)",
				"void Stage4_FallbackAndStatus(TeardownContext& ctx)");
			const std::string stage3PostWorker = sliceBetween(stage3Fn,
				"if (ctx.reason == TeardownReason::PathwaySwitchOriginalPostWorker)",
				"ReleasePostWorkerHostGpu(*s);");
			Assert::IsFalse(stage3PostWorker.empty(), L"Stage 3 PathwaySwitchOriginalPostWorker branch precedes ReleasePostWorkerHostGpu");
			Assert::IsTrue(stage3PostWorker.find("s->CaptureReleaseGpu();") != std::string::npos &&
				stage3PostWorker.find("VpMotion::VectorEngine::ReleaseProducerFor(s);") != std::string::npos,
				L"Phase 1b: Stage 3 PathwaySwitchOriginalPostWorker releases CaptureReleaseGpu and VectorEngine producer");

			// Stage 4 preserves "pipeline settings" when ctx.keepSettingsProblem is true.
			const std::string stage4Fn = sliceBetween(teardown,
				"void Stage4_FallbackAndStatus(TeardownContext& ctx)",
				"void Stage5_ShaderCacheAndHubForget(TeardownContext& ctx)");
			Assert::IsTrue(stage4Fn.find("ctx.keepSettingsProblem") != std::string::npos &&
				stage4Fn.find("\"pipeline settings\"") != std::string::npos,
				L"Phase 1b: Stage 4 respects ctx.keepSettingsProblem for pipeline settings");

			// Table-entry-bounded ReasonBit assertions for Stages 0, 1, 3, and 4.
			const std::string tableBlock = sliceBetween(teardown, "kHostTeardownTable[kHostTeardownStageCount]", "static_assert(kHostTeardownTable[0]");
			Assert::IsFalse(tableBlock.empty(), L"kHostTeardownTable present");
			const std::string stage0Entry = sliceBetween(tableBlock, "TeardownStage::StopAsyncDemands,", "TeardownStage::PreHubHostResources,");
			const std::string stage1Entry = sliceBetween(tableBlock, "TeardownStage::PreHubHostResources,", "TeardownStage::HubFanOut,");
			const std::string stage3Entry = sliceBetween(tableBlock, "TeardownStage::PostWorkerHostGpu,", "TeardownStage::FallbackAndStatus,");
			const std::string stage4Entry = sliceBetween(tableBlock, "TeardownStage::FallbackAndStatus,", "TeardownStage::ShaderCacheAndHubForget,");
			Assert::IsTrue(stage0Entry.find("HostTeardownStageReasonMask(TeardownStage::StopAsyncDemands)") != std::string::npos,
				L"Phase 1b: Stage 0 table entry delegates to HostTeardownStageReasonMask(StopAsyncDemands)");
			Assert::IsTrue(stage1Entry.find("HostTeardownStageReasonMask(TeardownStage::PreHubHostResources)") != std::string::npos,
				L"Phase 1b: Stage 1 table entry delegates to HostTeardownStageReasonMask(PreHubHostResources)");
			Assert::IsTrue(stage3Entry.find("HostTeardownStageReasonMask(TeardownStage::PostWorkerHostGpu)") != std::string::npos,
				L"Phase 1b: Stage 3 table entry delegates to HostTeardownStageReasonMask(PostWorkerHostGpu)");
			Assert::IsTrue(stage4Entry.find("HostTeardownStageReasonMask(TeardownStage::FallbackAndStatus)") != std::string::npos,
				L"Phase 1b: Stage 4 table entry delegates to HostTeardownStageReasonMask(FallbackAndStatus)");

			const size_t preSwitch = core.find("TeardownReason::PathwaySwitchOriginal;");
			const size_t notifySettings = core.find("RendererExtension::Lifecycle::SettingsApplied", preSwitch == std::string::npos ? 0 : preSwitch);
			const size_t postSwitch = core.find("TeardownReason::PathwaySwitchOriginalPostWorker;", notifySettings == std::string::npos ? 0 : notifySettings);
			Assert::IsTrue(preSwitch != std::string::npos && notifySettings != std::string::npos && postSwitch != std::string::npos &&
				preSwitch < notifySettings && notifySettings < postSwitch,
				L"Phase 1b: CoreSegments.inl runs PathwaySwitchOriginal before SettingsApplied and PathwaySwitchOriginalPostWorker after");

			// 4. Direct behavioral contract check of the single-source-of-truth teardown stage masks & order
			//    (HostTeardownStageReasonMask is consumed directly by kHostTeardownTable[] in LvrHostTeardown.cpp).
			using VpvHostTeardown::HostTeardownStageReasonMask;
			using VpvHostTeardown::ReasonBit;
			using VpvHostTeardown::TeardownReason;
			using VpvHostTeardown::TeardownStage;

			Assert::AreEqual<size_t>(7u, VpvHostTeardown::kHostTeardownStageCount);
			Assert::AreEqual<uint8_t>(0u, static_cast<uint8_t>(TeardownStage::StopAsyncDemands));
			Assert::AreEqual<uint8_t>(1u, static_cast<uint8_t>(TeardownStage::PreHubHostResources));
			Assert::AreEqual<uint8_t>(2u, static_cast<uint8_t>(TeardownStage::HubFanOut));
			Assert::AreEqual<uint8_t>(3u, static_cast<uint8_t>(TeardownStage::PostWorkerHostGpu));
			Assert::AreEqual<uint8_t>(4u, static_cast<uint8_t>(TeardownStage::FallbackAndStatus));
			Assert::AreEqual<uint8_t>(5u, static_cast<uint8_t>(TeardownStage::ShaderCacheAndHubForget));
			Assert::AreEqual<uint8_t>(6u, static_cast<uint8_t>(TeardownStage::DestructorSafetyNet));

			auto stagesForReason = [&](TeardownReason reason) {
				std::vector<uint8_t> fired;
				const uint32_t bit = ReasonBit(reason);
				for (uint8_t i = 0; i < VpvHostTeardown::kHostTeardownStageCount; ++i)
				{
					if ((HostTeardownStageReasonMask(static_cast<TeardownStage>(i)) & bit) != 0u)
						fired.push_back(i);
				}
				return fired;
			};
			auto assertFired = [&](TeardownReason reason, std::initializer_list<uint8_t> expected, const wchar_t* msg) {
				const std::vector<uint8_t> actual = stagesForReason(reason);
				Assert::AreEqual(expected.size(), actual.size(), msg);
				size_t idx = 0;
				for (uint8_t stage : expected)
					Assert::AreEqual<uint8_t>(stage, actual[idx++], msg);
			};

			assertFired(TeardownReason::GpuReleased, { 0, 1, 2, 3, 5 }, L"GpuReleased runs stages {0,1,2,3,5}");
			assertFired(TeardownReason::PathwaySwitchOriginal, { 0, 1, 4 }, L"PathwaySwitchOriginal runs stages {0,1,4}");
			assertFired(TeardownReason::PathwaySwitchOriginalPostWorker, { 3 }, L"PathwaySwitchOriginalPostWorker runs stage {3}");
			assertFired(TeardownReason::BeforeStop, { 0 }, L"BeforeStop runs stage {0}");
			assertFired(TeardownReason::AfterRetire, { 5 }, L"AfterRetire runs stage {5}");
			assertFired(TeardownReason::RendererDestroying, { 0, 5 }, L"RendererDestroying runs stages {0,5}");
			assertFired(TeardownReason::ImplDestroying, { 6 }, L"ImplDestroying runs stage {6}");

			// Negative control: invalid/unknown stage enum returns zero mask.
			Assert::AreEqual<uint32_t>(0u, HostTeardownStageReasonMask(static_cast<TeardownStage>(99)),
				L"unknown TeardownStage must return zero reason mask");
		}

		// Team 6 L1-1: GpuReleased must reach both the primary HostSlots entry AND a distinct OverflowTable host
		// (pre-fix early return skipped overflow->ReleaseGpu()), while SettingsApplied still returns early.
		BEGIN_TEST_METHOD_ATTRIBUTE(DeviceReleaseReachesBothViewAndDistinctOverflow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DeviceReleaseReachesBothViewAndDistinctOverflow)
		{
			LifecycleHubScope hub;
			int fillerKeys[16]{};
			Counts fillerCounts[16]{};
			std::vector<std::unique_ptr<Vpv::Capture::HostBinding>> fillers;
			fillers.reserve(16);
			for (int i = 0; i < 16; ++i)
				fillers.emplace_back(new Vpv::Capture::HostBinding(&fillerKeys[i],
					std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(fillerCounts[i], false))));

			int target = 0;
			Counts overflowCounts;
			std::unique_ptr<Vpv::Capture::HostBinding> overflowBind(new Vpv::Capture::HostBinding(&target,
				std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(overflowCounts, false))));
			Assert::IsFalse(overflowBind->Registered(), L"precondition: 17th host goes to OverflowTable");

			// Free one primary slot and register a distinct primary view for the same host key so BOTH tables hold distinct views.
			fillers[0].reset();
			Counts viewCounts;
			std::unique_ptr<Vpv::Capture::HostBinding> viewBind(new Vpv::Capture::HostBinding(&target,
				std::unique_ptr<Vpv::Capture::ICaptureHost>(new FakeHost(viewCounts, false))));
			Assert::IsTrue(viewBind->Registered(), L"precondition: primary view registered in HostSlots");

			RE::NotifyLifecycle(RE::Lifecycle::GpuReleased, &target);
			Assert::AreEqual(1, viewCounts.release, L"primary HostSlots view must receive GpuReleased");
			Assert::AreEqual(1, overflowCounts.release, L"distinct OverflowTable host must also receive GpuReleased");

			// Negative control: SettingsApplied still returns early after primary view and does not touch overflow.
			RE::NotifyLifecycle(RE::Lifecycle::SettingsApplied, &target);
			Assert::AreEqual(1, viewCounts.settings, L"primary view receives SettingsApplied");
			Assert::AreEqual(0, overflowCounts.settings, L"negative control: SettingsApplied must not fan out to overflow");
			Assert::AreEqual(1, viewCounts.release);
			Assert::AreEqual(1, overflowCounts.release);
		}
	};
}
