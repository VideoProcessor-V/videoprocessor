// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Wave-1 Prompt 09: Independent Adversarial Regression Tests for TEST-22, TEST-23, TEST-24,
// PROD-24, PROD-25, and SEAM-27..31.
// Built without precompiled header under C++14; every test carries non-circular analytical
// ground truth, in-test negative controls, RAII singleton/device cleanup, and explicit
// Cpu / GpuWarp category attributes.

#include "pch.h"
#include "CppUnitTest.h"

#include <AnalysisFrame.h>
#include <ConfigFile.h>
#include <IRenderer.h>
#include <VideoFrameEncoding.h>

#include <VP-V/abi/RendererAbiBridge.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/core/OverloadOrder.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/ProductSlots.h>
#include <VP-V/core/Products.h>
#include <VP-V/core/RunningPathway.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/SchedulerContract.h>
#include <VP-V/core/ScratchArena.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/core/VpvGpuPassPl.h>
#include <VP-V/core/VramGovernor.h>
#include <VP-V/core/VramUsers.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/host/RendererExtension.h>
#include <VP-V/modules/control/config/VpvRendererFields.h>
#include <VP-V/modules/control/skeleton/PlTexBackend.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/SourceUnpackGpu.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/AnalysisLumaDomain.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionDetector.h>
#include <VP-V/modules/input/source_analysis/SourceResolutionMonitor.h>
#include <VP-V/modules/input/source_analysis/VpFrameAnalysis.h>
#include <VP-V/modules/input/source_analysis/VpvAnalysisLuma.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/lane/shared/SourceStats.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/EstimateState.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTrajectory.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectTypes.h>
#include <VP-V/modules/motion/estimation/global_model/CameraMotion.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSmoother.h>
#include <VP-V/modules/motion/estimation/matcher/DejudderWarp.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>
#include <VP-V/modules/repair/temporal_detail/host/tests/TdHostTestSupport.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace P2TestAndSeamAuditFixTestsNs
{
	namespace
	{
		// ---- RAII Singleton & Resource Scope Guards ----

		struct P2AuditScopedVramReset
		{
			P2AuditScopedVramReset()
			{
				VpSkeleton::VramUsers::Instance().ResetForTesting();
			}
			~P2AuditScopedVramReset()
			{
				VpSkeleton::VramUsers::Instance().ResetForTesting();
			}
		};

		struct P2AuditScopedGovernorPlan
		{
			~P2AuditScopedGovernorPlan()
			{
				Clear();
			}
			void PublishShed(VpSkeleton::VramUserId id)
			{
				auto p = std::make_shared<VpSkeleton::GovernorPlan>();
				VpSkeleton::UserGrant g{};
				g.id = id;
				g.level = 1;
				g.bytes = 0;
				g.shed = true;
				g.reduced = true;
				p->grants.push_back(g);
				VpSkeleton::VramUsers::Instance().SetGovernorPlan(this, p);
			}
			void Clear()
			{
				VpSkeleton::VramUsers::Instance().ClearGovernorPlan(this);
			}
		};

		struct P2AuditScopedHubReset
		{
			P2AuditScopedHubReset()
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			~P2AuditScopedHubReset()
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
		};

		struct P2AuditScopedTapStore
		{
			const void* owner = nullptr;
			P2AuditScopedTapStore(const void* ownerIn, FrameAnalysis::Store* store)
				: owner(ownerIn)
			{
				VpFrameAnalysis::SourceFrameTap::SetStore(owner, store);
			}
			~P2AuditScopedTapStore()
			{
				if (owner != nullptr)
					VpFrameAnalysis::SourceFrameTap::SetStore(owner, nullptr);
			}
		};

		struct P2AuditScopedSourceRingFeed
		{
			const void* host = nullptr;
			std::shared_ptr<Vpv::Capture::SourceRing> ring;
			P2AuditScopedSourceRingFeed(const void* hostIn, const std::shared_ptr<Vpv::Capture::SourceRing>& ringIn)
				: host(hostIn), ring(ringIn)
			{
				if (host != nullptr && ring)
					VpSkeleton::SourceRingFeeds::Register(host, ring);
			}
			~P2AuditScopedSourceRingFeed()
			{
				if (host != nullptr)
					VpSkeleton::SourceRingFeeds::Unregister(host);
				if (ring)
				{
					ring->SetWanted(false);
					ring->ReleaseGraveyard();
				}
			}
		};

		struct P2AuditScopedRunningPathway
		{
			int savedState = 0;
			P2AuditScopedRunningPathway()
				: savedState(Vpv::RunningPathway::Value().load())
			{
			}
			~P2AuditScopedRunningPathway()
			{
				Vpv::RunningPathway::SetForTesting(savedState);
			}
		};

		struct P2AuditScopedCameraBlend
		{
			const void* host = nullptr;
			explicit P2AuditScopedCameraBlend(const void* hostIn) : host(hostIn)
			{
				Vpv::MotionHost::ResetCameraBlend(host);
			}
			~P2AuditScopedCameraBlend()
			{
				Vpv::MotionHost::ResetCameraBlend(host);
			}
		};

		struct P2AuditScopedCfgFile
		{
			std::string dir;
			std::string cfgPath;
			explicit P2AuditScopedCfgFile(const std::string& body)
			{
				char tmpDir[MAX_PATH] = {};
				char tmpName[MAX_PATH] = {};
				Assert::IsTrue(GetTempPathA(MAX_PATH, tmpDir) != 0);
				Assert::IsTrue(GetTempFileNameA(tmpDir, "p2a", 0, tmpName) != 0);
				DeleteFileA(tmpName);
				dir = tmpName;
				Assert::IsTrue(CreateDirectoryA(dir.c_str(), nullptr) != FALSE);
				cfgPath = dir + "/VideoProcessor.cfg";
				std::ofstream out(cfgPath.c_str(), std::ios::binary | std::ios::trunc);
				Assert::IsTrue(out.is_open());
				out << body;
			}
			~P2AuditScopedCfgFile()
			{
				if (!cfgPath.empty())
					DeleteFileA(cfgPath.c_str());
				if (!dir.empty())
					RemoveDirectoryA(dir.c_str());
			}
		};

		inline void P2AuditWriteLe16(uint8_t* dst, uint16_t val)
		{
			dst[0] = static_cast<uint8_t>(val & 0xFFu);
			dst[1] = static_cast<uint8_t>((val >> 8) & 0xFFu);
		}

		inline std::string P2AuditStripCr(std::string s)
		{
			s.erase(std::remove(s.begin(), s.end(), '\r'), s.end());
			return s;
		}

		inline std::string P2AuditSliceBetween(const std::string& src, const char* startTok, const char* endTok)
		{
			const size_t a = src.find(startTok);
			if (a == std::string::npos)
				return std::string();
			const size_t b = endTok ? src.find(endTok, a + 1u) : src.size();
			if (b == std::string::npos || b <= a)
				return std::string();
			return src.substr(a, b - a);
		}

		inline std::string P2AuditStripCppComments(const std::string& src)
		{
			std::string out;
			out.reserve(src.size());
			size_t i = 0;
			const size_t n = src.size();
			while (i < n)
			{
				const char c = src[i];
				if (c == '"' || c == '\'')
				{
					const char quote = c;
					out.push_back(src[i++]);
					while (i < n)
					{
						const char sc = src[i++];
						out.push_back(sc);
						if (sc == '\\' && i < n)
						{
							out.push_back(src[i++]);
						}
						else if (sc == quote)
						{
							break;
						}
					}
					continue;
				}
				if (c == '/' && i + 1 < n && src[i + 1] == '/')
				{
					i += 2;
					while (i < n && src[i] != '\n')
						++i;
					continue;
				}
				if (c == '/' && i + 1 < n && src[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/'))
					{
						if (src[i] == '\n')
							out.push_back('\n');
						++i;
					}
					if (i + 1 < n)
						i += 2;
					else
						i = n;
					out.push_back(' ');
					continue;
				}
				out.push_back(src[i++]);
			}
			return out;
		}

		inline std::string P2AuditExtractBraceBlock(const std::string& stripped, const char* prefix)
		{
			const size_t start = stripped.find(prefix);
			if (start == std::string::npos)
				return std::string();
			const size_t open = stripped.find('{', start + std::strlen(prefix));
			if (open == std::string::npos)
				return std::string();
			int depth = 0;
			const size_t n = stripped.size();
			for (size_t i = open; i < n; ++i)
			{
				const char c = stripped[i];
				if (c == '"' || c == '\'')
				{
					const char quote = c;
					++i;
					while (i < n)
					{
						if (stripped[i] == '\\' && i + 1 < n)
							i += 2;
						else if (stripped[i] == quote)
							break;
						else
							++i;
					}
					continue;
				}
				if (c == '{')
					++depth;
				else if (c == '}')
				{
					--depth;
					if (depth == 0)
						return stripped.substr(start, i - start + 1u);
				}
			}
			return std::string();
		}

		// ---- TEST-22(a) Mock IFieldSource ----
		struct P2AuditMockFieldSource final : public Dejudder::IFieldSource
		{
			pl_tex fieldTex = nullptr;
			pl_tex trustTex = nullptr;
			pl_tex subFieldTex = nullptr;
			pl_tex grainErrorTex = nullptr;
			uint64_t fromSeq = 77u;
			uint64_t toSeq = 78u;
			bool liveValid = true;
			uint64_t resetCalls = 0u;
			uint64_t leaseLostCalls = 0u;

			bool LiveFieldSet(Set& set) const override
			{
				if (!liveValid)
					return false;
				set.field = fieldTex;
				set.frameTrust = trustTex;
				set.subField = subFieldTex;
				set.grainError = grainErrorTex;
				set.from = fromSeq;
				set.to = toSeq;
				return true;
			}
			void CaptureSnapshot(const Set&, uint64_t) override {}
			SnapshotState SnapshotFieldSet(uint64_t, Set&) const override
			{
				return SnapshotState::None;
			}
			void NoteSnapshotLeaseLost() override { ++leaseLostCalls; }
			void ResetSnapshot() override { ++resetCalls; }
		};

		// ---- SEAM-28 Mock ABI Bridge Host & Plain IVideoRenderer ----
		struct P2AuditAbiBridgeHost
		{
			mutable std::vector<std::string> calls;
			bool answer = true;
			bool unattachedLocked = false;
			CString replyText = CString(L"ok");

			bool GetModuleStatus(const char* mod, CString& status) const
			{
				calls.push_back(std::string("GetModuleStatus:") + (mod ? mod : "(null)"));
				status = replyText;
				return answer;
			}
			bool InvokeModuleCommand(const char* mod, const char* cmd, CString& reply)
			{
				const std::string m = mod ? mod : "(null)";
				const std::string c = cmd ? cmd : "(null)";
				calls.push_back("InvokeModuleCommand:" + m + ":" + c);
				bool recognized = false;
				bool isOriginal = true;
				const bool synced = Vpv::RunningPathway::HandleSyncModuleCommand(
					mod, cmd, unattachedLocked, this, recognized, isOriginal);
				if (recognized)
				{
					if (!synced)
						return false;
					reply = CString(L"status=ok");
					return true;
				}
				reply = replyText;
				return answer;
			}
			bool GetDejudderStatus(CString& s) const { s = replyText; return answer; }
			bool GetSourceResolutionStatus(CString& s) const { s = replyText; return answer; }
			bool GetFallbacksStatus(CString& s) const { s = replyText; return answer; }
			bool GetLedDriveStatus(CString& s) const { s = replyText; return answer; }
			bool WriteDiagnosticHistory(VpDiagnosticHistorySink, void*, int64_t) const { return answer; }
			bool SuspendLedDriveForTest(CString& s) { s = replyText; return answer; }
			void ResumeLedDriveAfterTest() {}
			bool StopLedDriveForShutdown() { return answer; }
			bool GetIntentStatus(IntentStatus&) const { return answer; }
			bool GetContentIntentStatus(ContentIntentStatus&) const { return answer; }
			void SetAmbientLux(double, bool, double) {}
			bool GetCalibrationOutput(Calibration::PatternOutputInfo&) const { return answer; }
			bool SetCalibrationPattern(const Calibration::PatternRequest&, CString& r) { r = replyText; return answer; }
			bool SupportsTimedFileFrames() const { return answer; }
			void OnTimedVideoFrame(VideoFrame&, const FileFrameTiming&) {}
			bool WaitForFileFrameSlot(uint32_t) { return answer; }
			void CancelFileFrameWait() {}
			void SetQueueDelayBudget(int) {}
			void SetActivePictureLookaheadAutomatic(bool) {}
			bool ToggleDvCompareCapture(CString& s) { s = replyText; return answer; }
		};

		class P2AuditPlainRenderer final : public IVideoRenderer
		{
		public:
			size_t GetConvertedQueueSize() override { return 0; }
			bool OnVideoState(VideoStateComPtr&) override { return true; }
			void OnVideoFrame(VideoFrame&) override {}
			HRESULT OnWindowsEvent(LONG_PTR, LONG_PTR) override { return S_OK; }
			void Build() override {}
			void Start() override {}
			void Stop() override {}
			void Reset() override {}
			void OnSize() override {}
			void OnPaint() override {}
			void SetFrameQueueMaxSize(size_t) override {}
			void SetSceneAwareTimingCorrection(bool) override {}
			size_t GetFrameQueueSize() override { return 0; }
			double EntryLatencyMs() const override { return 0.0; }
			double ExitLatencyMs() const override { return 0.0; }
			uint64_t DroppedFrameCount() const override { return 0; }

			Vpv::RendererAbiBridge* offer = nullptr;
			int queryCount = 0;
			Vpv::ScopedExtensionProvider extProvider{ this, [this](const char* iid) -> void* {
				++queryCount;
				return offer ? offer->Query(iid) : nullptr;
			} };
		};

		// ---- SEAM-30 Synthetic P4 Record Builders ----
		inline int P2AuditDetNoise(uint32_t x, uint32_t y, uint32_t k)
		{
			uint32_t h = (x * 73856093u) ^ (y * 19349663u) ^ (k * 83492791u);
			h ^= h >> 13;
			h *= 0x5bd1e995u;
			h ^= h >> 15;
			return static_cast<int>(h % 257u) - 128;
		}

		inline VpUnit::SourceStats::Record P2AuditMakeShotAP4(double gain, uint32_t k)
		{
			constexpr uint32_t kW = 160u, kH = 90u;
			constexpr double kBlack = 4096.0;
			std::vector<uint16_t> half(static_cast<size_t>(kW) * kH);
			for (uint32_t y = 0; y < kH; ++y)
			{
				for (uint32_t x = 0; x < kW; ++x)
				{
					// Shot A: bright left-to-right horizontal ramp in lower band [6000..26000].
					const double base = 6000.0 + (20000.0 * static_cast<double>(x)) / static_cast<double>(kW - 1u);
					const double v = kBlack + gain * (base - kBlack) + static_cast<double>(P2AuditDetNoise(x, y, k));
					half[static_cast<size_t>(y) * kW + x] =
						static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
				}
			}
			std::vector<uint8_t> buf(VpUnit::SourceStats::kRecordBytes);
			VpUnit::SourceStats::Record rec{};
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), kW, kH, buf.data(), buf.size()));
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf.data(), buf.size(), &rec));
			return rec;
		}

		inline VpUnit::SourceStats::Record P2AuditMakeShotBP4(double gain, uint32_t k)
		{
			constexpr uint32_t kW = 160u, kH = 90u;
			constexpr double kBlack = 4096.0;
			std::vector<uint16_t> half(static_cast<size_t>(kW) * kH);
			for (uint32_t y = 0; y < kH; ++y)
			{
				for (uint32_t x = 0; x < kW; ++x)
				{
					// Shot B: orthogonal bottom-to-top high-key ramp + quadrant inversion [34000..58000]
					// (disjoint histogram & orthogonal spatial gradient vs Shot A).
					const double vRamp = 34000.0 + (22000.0 * static_cast<double>(kH - 1u - y)) / static_cast<double>(kH - 1u);
					const double checker = (((x / 20u) ^ (y / 15u)) & 1u) ? 2000.0 : -2000.0;
					const double base = vRamp + checker;
					const double v = kBlack + gain * (base - kBlack) + static_cast<double>(P2AuditDetNoise(x, y, k + 500u));
					half[static_cast<size_t>(y) * kW + x] =
						static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
				}
			}
			std::vector<uint8_t> buf(VpUnit::SourceStats::kRecordBytes);
			VpUnit::SourceStats::Record rec{};
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), kW, kH, buf.data(), buf.size()));
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf.data(), buf.size(), &rec));
			return rec;
		}

		inline VpUnit::SourceStats::Record P2AuditMakeBlackP4(uint32_t k)
		{
			constexpr uint32_t kW = 160u, kH = 90u;
			constexpr double kBlack = 4096.0;
			std::vector<uint16_t> half(static_cast<size_t>(kW) * kH);
			for (uint32_t y = 0; y < kH; ++y)
			{
				for (uint32_t x = 0; x < kW; ++x)
				{
					const double v = kBlack + static_cast<double>(P2AuditDetNoise(x, y, k + 900u)) * 0.25;
					half[static_cast<size_t>(y) * kW + x] =
						static_cast<uint16_t>((std::min)(65535.0, (std::max)(0.0, std::floor(v + 0.5))));
				}
			}
			std::vector<uint8_t> buf(VpUnit::SourceStats::kRecordBytes);
			VpUnit::SourceStats::Record rec{};
			Assert::IsTrue(VpUnit::SourceStats::ComputeRecord(half.data(), kW, kH, buf.data(), buf.size()));
			Assert::IsTrue(VpUnit::SourceStats::ReadRecord(buf.data(), buf.size(), &rec));
			return rec;
		}
	}

	// =========================================================================
	// Pure CPU Adversarial Regression Suite (Explicit Category = "Cpu")
	// =========================================================================
	TEST_CLASS(P2TestAndSeamAuditFixCpuTests)
	{
	public:
		// TEST-22(a): Bind a non-null MotionWarp + non-null mock IFieldSource to EstimateState::dejudder so
		// reverting EstimateState::LiveBwd() would fail hard, with an in-test null negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Test22a_EstimateStateNonNullMockFieldSourceKeepsLiveBwdNullptr)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test22a_EstimateStateNonNullMockFieldSourceKeepsLiveBwdNullptr)
		{
			VpMotion::VectorEngine engine;
			VpMotion::EstimateState<int> st(engine);

			// Negative control: uninitialized st.dejudder == nullptr returns nullptr for all three accessors.
			Assert::IsNull(st.dejudder.get());
			Assert::IsNull(st.LiveField(), L"negative control: null dejudder returns null LiveField");
			Assert::IsNull(st.LiveTrust(), L"negative control: null dejudder returns null LiveTrust");
			Assert::IsNull(st.LiveBwd(), L"negative control: null dejudder returns null LiveBwd");

			// Positive adversarial setup: bind non-null MotionWarp + non-null mock IFieldSource with non-null
			// synthetic pl_tex handles so LiveField() and LiveTrust() are provably non-null while LiveBwd()
			// MUST still return nullptr (unverified half-res search backward texture must never escape as bwd).
			pl_gpu_t stubDevice{};
			pl_tex_t fakeFieldTex{};
			pl_tex_t fakeTrustTex{};
			P2AuditMockFieldSource mockSource;
			mockSource.fieldTex = &fakeFieldTex;
			mockSource.trustTex = &fakeTrustTex;

			st.dejudder.reset(new Dejudder::MotionWarp(nullptr, &stubDevice));
			st.dejudder->SetFieldSource(&mockSource);
			st.dejudderLiveFieldFrom = 77u;

			Assert::IsNotNull(st.dejudder.get(), L"st.dejudder must be non-null");
			Assert::AreEqual(uint64_t(1), mockSource.resetCalls, L"SetFieldSource must bind and reset fresh IFieldSource");
			Assert::IsTrue(st.LiveField() == &fakeFieldTex, L"bound mock IFieldSource must drive non-null LiveField()");
			Assert::IsTrue(st.LiveTrust() == &fakeTrustTex, L"bound mock IFieldSource must drive non-null LiveTrust()");
			Assert::IsNull(st.LiveBwd(),
				L"TEST-22(a): LiveBwd() must remain nullptr even when st.dejudder and its IFieldSource are non-null");

			// Toggling liveValid = false proves LiveField()/LiveTrust() genuinely read through mockSource:
			mockSource.liveValid = false;
			Assert::IsNull(st.LiveField(), L"retracted mock IFieldSource must fall back to null unbound member");
			Assert::IsNull(st.LiveTrust());
			mockSource.liveValid = true;
			Assert::IsTrue(st.LiveField() == &fakeFieldTex);

			st.dejudder->SetFieldSource(nullptr);
			st.dejudder.reset();
		}

		// TEST-23(a): RAII-guarded co-owner losslessSteps > 0 merging in BOTH registration orders (A->B and B->A)
		// across VramUsers::Take() and PlanTiers(), with negative control against last-writer-wins / 0-clobbering.
		BEGIN_TEST_METHOD_ATTRIBUTE(Test23a_VramUsersAndPlanTiersMergeCoOwnerLosslessStepsOrderIndependently)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test23a_VramUsersAndPlanTiersMergeCoOwnerLosslessStepsOrderIndependently)
		{
			using namespace VpSkeleton;
			constexpr uint64_t kMB = 1024ull * 1024ull;
			P2AuditScopedVramReset vramResetGuard;

			auto runOrderPair = [&](const VramUser& a, const VramUser& b) -> std::pair<VramUser, VramUser>
			{
				int ownerA = 0, ownerB = 0;

				VramUsers::Instance().ResetForTesting();
				VramUsers::Instance().Declare(&ownerA, a, a.heldBytes);
				VramUsers::Instance().Declare(&ownerB, b, b.heldBytes);
				const VramUsers::Snapshot snapAB = VramUsers::Instance().Take();
				Assert::AreEqual(size_t(1), snapAB.users.size());

				VramUsers::Instance().ResetForTesting();
				VramUsers::Instance().Declare(&ownerB, b, b.heldBytes);
				VramUsers::Instance().Declare(&ownerA, a, a.heldBytes);
				const VramUsers::Snapshot snapBA = VramUsers::Instance().Take();
				Assert::AreEqual(size_t(1), snapBA.users.size());

				return std::make_pair(snapAB.users[0], snapBA.users[0]);
			};

			// Case 1: ownerA (lossless=false, losslessSteps=2) vs ownerB (lossless=false, losslessSteps=1).
			// Conservative minimum across co-owners is 1 lossless step (step 1->2 is already lossy for ownerB!).
			{
				VramUser uA;
				uA.id = kUserTemporalDetail;
				uA.tier = Tier::T1;
				uA.lossless = false;
				uA.losslessSteps = 2;
				uA.shedOrder = 5;
				uA.levels = { 90 * kMB, 60 * kMB, 30 * kMB, 0 };
				uA.heldBytes = 10 * kMB;

				VramUser uB = uA;
				uB.losslessSteps = 1;
				uB.levels = { 60 * kMB, 40 * kMB, 20 * kMB, 0 };
				uB.heldBytes = 15 * kMB;

				const std::pair<VramUser, VramUser> res = runOrderPair(uA, uB);
				Assert::IsFalse(res.first.lossless);
				Assert::IsFalse(res.second.lossless);
				Assert::AreEqual(uint8_t(1), res.first.losslessSteps, L"A->B must keep conservative min losslessSteps = 1");
				Assert::AreEqual(uint8_t(1), res.second.losslessSteps, L"B->A must keep conservative min losslessSteps = 1");
				Assert::AreEqual(res.first.levels[0], res.second.levels[0]);
				Assert::AreEqual(uint64_t(150 * kMB), res.first.levels[0]);

				// Verify PlanVram honours merged losslessSteps == 1 vs a lower-shedOrder lossy peer:
				// Total = 150 + 40 = 190 MB. At budget 95 MB:
				//   - Merged user sheds lossless step 0->1 (-50 MB -> 140 MB).
				//   - Next step 1->2 on merged user is LOSSY (shedOrder 5), so lossyPeer (shedOrder 0, -40 MB -> 100 MB)
				//     MUST shed BEFORE merged user's step 1->2!
				VramUser lossyPeer;
				lossyPeer.id = 0x222;
				lossyPeer.tier = Tier::T1;
				lossyPeer.lossless = false;
				lossyPeer.losslessSteps = 0;
				lossyPeer.shedOrder = 0;
				lossyPeer.levels = { 40 * kMB, 0 };

				GovernorInput gi;
				// GovernorBudget clamps headroom to kHeadroomMax = 0.90 -> 0.90 * 120 MB = 108 MB effective budget:
				// 190 MB -> step 0->1 (-50 MB -> 140 MB > 108 MB) -> lossyPeer 0->1 (-40 MB -> 100 MB <= 108 MB)!
				gi.card.vramBudgetBytes = 120 * kMB;
				gi.headroom = 0.90;
				gi.users = { res.second, lossyPeer };
				const GovernorPlan gp = PlanVram(gi);
				Assert::AreEqual(size_t(1), gp.Find(kUserTemporalDetail)->level,
					L"conservative losslessSteps=1 stops lossless shedding at level 1 while lower-order lossyPeer sheds");
				Assert::AreEqual(size_t(1), gp.Find(0x222)->level,
					L"lower-order lossyPeer must shed before co-owner's lossy step 1->2");

				// In-test negative control: naive last-writer-wins (losslessSteps = 2) on the exact same budget
				// wrongly treats step 1->2 (-50 MB -> 90 MB <= 108 MB) as lossless and sheds kUserTemporalDetail to level 2 while sparing lossyPeer!
				VramUser buggyLastWins = res.second;
				buggyLastWins.losslessSteps = 2;
				GovernorInput giBuggy = gi;
				giBuggy.users = { buggyLastWins, lossyPeer };
				const GovernorPlan gpBuggy = PlanVram(giBuggy);
				Assert::AreEqual(size_t(2), gpBuggy.Find(kUserTemporalDetail)->level,
					L"negative control: naive losslessSteps=2 wrongly sheds lossy co-owner step before lossyPeer");
				Assert::AreEqual(size_t(0), gpBuggy.Find(0x222)->level);
			}

			// Case 2: ownerA (lossless=false, losslessSteps=3, Tier::T2, shedOrder=2, holdLevel=2) vs
			// ownerB (lossless=false, losslessSteps=2, Tier::T1, shedOrder=7, holdLevel=3).
			// Both orders must commute across losslessSteps (min=2), tier (min=T1), shedOrder (max=7), holdLevel (min=2), and heldBytes (sum)!
			{
				VramUser uA;
				uA.id = kUserNvofCamera;
				uA.tier = Tier::T2;
				uA.lossless = false;
				uA.losslessSteps = 3;
				uA.shedOrder = 2;
				uA.holdLevel = 2;
				uA.heldBytes = 12 * kMB;
				uA.levels = { 80 * kMB, 60 * kMB, 40 * kMB, 20 * kMB, 0 };

				VramUser uB;
				uB.id = kUserNvofCamera;
				uB.tier = Tier::T1;
				uB.lossless = false;
				uB.losslessSteps = 2;
				uB.shedOrder = 7;
				uB.holdLevel = 3;
				uB.heldBytes = 18 * kMB;
				uB.levels = { 40 * kMB, 30 * kMB, 20 * kMB, 10 * kMB, 0 };

				const std::pair<VramUser, VramUser> res = runOrderPair(uA, uB);
				Assert::IsFalse(res.first.lossless);
				Assert::IsFalse(res.second.lossless);
				Assert::AreEqual(uint8_t(2), res.first.losslessSteps, L"losslessSteps 3 vs 2 (A->B) -> 2");
				Assert::AreEqual(uint8_t(2), res.second.losslessSteps, L"losslessSteps 2 vs 3 (B->A) -> 2");
				Assert::IsTrue(res.first.tier == Tier::T1 && res.second.tier == Tier::T1);
				Assert::AreEqual(uint8_t(7), res.first.shedOrder);
				Assert::AreEqual(uint8_t(7), res.second.shedOrder);
				Assert::AreEqual(size_t(2), res.first.holdLevel);
				Assert::AreEqual(size_t(2), res.second.holdLevel);
				Assert::AreEqual(uint64_t(30 * kMB), res.first.heldBytes);
				Assert::AreEqual(uint64_t(30 * kMB), res.second.heldBytes);
			}

			// Case 3: PlanTiers() governed-history product co-owner merge in ProductSlots.cpp:
			// Product 1 is a governed-history GPU lane product (history=2, historyFloor=1 -> u.lossless = false, u.losslessSteps = 1:
			// step 0->1 drops lane ring losslessly, step 1->2 drops temporal history lossily).
			// TierInput::otherUsers carries an external co-owner with ProductVramUserId(1) having losslessSteps = 1 vs
			// negative control losslessSteps = 0 (which forces even step 0->1 to be lossy so lossless/low-order peers shed first!).
			{
				std::vector<ProductDecl> decls(2);
				decls[0].id = 0;
				decls[0].token = "src_anc";
				decls[0].name = "src_anc";
				decls[0].backend = Backend::RenderOnly;
				decls[0].residency = Residency::Vram;
				decls[0].sourceFrame = true;
				decls[0].laneVisible = true;
				decls[0].size.fixedBytes = static_cast<uint32_t>(4u * kMB);

				decls[1].id = 1;
				decls[1].token = "co_owned_prod";
				decls[1].name = "co_owned_prod";
				decls[1].backend = Backend::GpuCompute;
				decls[1].tier = Tier::T1;
				decls[1].residency = Residency::Vram;
				decls[1].history = 2;
				decls[1].historyFloor = 1;
				decls[1].refRenderMs = 20.0f;
				detail::AddInput(decls[1], ProductId(0), 0);
				decls[1].size.fixedBytes = static_cast<uint32_t>(10u * kMB);

				const Registry reg(decls);
				ConsumerDecl c{};
				c.id = 1;
				AddConsume(c, ProductId(1));
				GraphSettings gs;
				gs.dims = { 1920, 1080 };
				gs.queueDepth = 2;
				gs.laneLead = 1;
				const Graph g = BuildGraph(reg, { c }, gs);
				Assert::IsTrue(g.valid);

				const uint16_t coId = ProductVramUserId(ProductId(1));
				VramUser coExternal;
				coExternal.id = coId;
				coExternal.name = "co_external";
				coExternal.tier = Tier::T1;
				coExternal.lossless = false;
				coExternal.losslessSteps = 1; // step 0->1 lossless, step 1->2 LOSSY!
				coExternal.shedOrder = 250;
				coExternal.levels = { 60 * kMB, 30 * kMB, 10 * kMB };

				VramUser lossyPeer;
				lossyPeer.id = 0x333;
				lossyPeer.name = "low_order_peer";
				lossyPeer.tier = Tier::T1;
				lossyPeer.lossless = false;
				lossyPeer.losslessSteps = 0;
				lossyPeer.shedOrder = 0; // sheds BEFORE coId's lossy step 1->2 (shedOrder 250)!
				lossyPeer.levels = { 25 * kMB, 0 };

				CardProfile ampleCard;
				ampleCard.vramBudgetBytes = 1024 * kMB;
				ampleCard.computeScale = 1.0;
				TierInput ti;
				ti.headroom = 0.90;
				ti.otherUsers = { coExternal, lossyPeer };
				const TierPlan amplePlan = PlanTiers(reg, g, ampleCard, ti);
				const UserGrant* ampleCo = amplePlan.governor.Find(coId);
				const UserGrant* ampleSrc = amplePlan.governor.Find(ProductVramUserId(ProductId(0)));
				Assert::IsNotNull(ampleCo);
				Assert::IsNotNull(ampleSrc);
				Assert::AreEqual(size_t(0), ampleCo->level, L"ample budget must keep co-owned governed product at level 0");

				// Compute exact effective budget right above (src_anc + coId_level1) so coId sheds lossless step 0->1
				// AND lossyPeer sheds 25->0 MB while coId's lossy history step 1->2 is preserved:
				// Product 1 levels: level0 = ring(5*10=50?) + live(20) + 60, level1 = live(20..30) + 30.
				// Let's derive exact level-1 bytes from coExternal(30 MB) + Product1 liveAt:
				const uint64_t totalAtAmple = ampleSrc->bytes + ampleCo->bytes + 25 * kMB;
				(void)totalAtAmple;
				// Step 0->1 drops Product1 ring + coExternal(60->30 = 30 MB); target effective budget = totalAtAmple - 30 MB - 25 MB:
				// Set effective budget = ampleSrc->bytes + (ampleCo->bytes - 60*kMB) + 30*kMB + 2*kMB (Wait: Product1 ring also drops on 0->1!).
				// Measure coId level-1 bytes directly by running with coExternal alone at tight budget, or check > level2:
				CardProfile tightCard = ampleCard;
				// Product1: historyFull=2, queueDepth=2, laneLead=1 -> ring = 2+1+2 = 5? livePool = 1+2 = 3 -> liveAt = 30 MB, ringAt = 50 MB:
				// coId levels = {80+60=140, 30+30=60, 20+10=30}; src_anc = 4 MB; lossyPeer = {25, 0}.
				// Effective budget = 70 MB (vramBudgetBytes = 80 MB * 0.90 = 72 MB):
				//   - level 0 total = 4 + 140 + 25 = 169 MB > 72 MB
				//   - coId lossless step 0->1: 4 + 60 + 25 = 89 MB > 72 MB
				//   - next coId step 1->2 is LOSSY (shedOrder 250), so lossyPeer (shedOrder 0) sheds 25->0: 4 + 60 + 0 = 64 MB <= 72 MB!
				tightCard.vramBudgetBytes = 80 * kMB;
				const TierPlan tightPlan = PlanTiers(reg, g, tightCard, ti);
				const UserGrant* tightCo = tightPlan.governor.Find(coId);
				const UserGrant* tightPeer = tightPlan.governor.Find(0x333);
				Assert::IsNotNull(tightCo);
				Assert::IsNotNull(tightPeer);
				Assert::AreEqual(size_t(1), tightCo->level,
					L"PlanTiers co-owner losslessSteps=1 must stop lossless shedding at level 1 and preserve history");
				Assert::AreEqual(size_t(1), tightPeer->level,
					L"lower-shedOrder lossyPeer must shed before coId's lossy history step 1->2");

				// In-test negative control: when coExternal has losslessSteps = 0 (immediately lossy, shedOrder 250),
				// at effective budget 150 MB (vramBudgetBytes = 170 MB * 0.90 = 153 MB < 169 MB), lossyPeer (shedOrder 0, -25 MB -> 144 MB <= 153 MB)
				// sheds BEFORE coId even takes step 0->1!
				VramUser coLossy0 = coExternal;
				coLossy0.losslessSteps = 0;
				TierInput tiNeg = ti;
				tiNeg.otherUsers = { coLossy0, lossyPeer };
				CardProfile midCard = ampleCard;
				midCard.vramBudgetBytes = 170 * kMB;
				const TierPlan negPlan = PlanTiers(reg, g, midCard, tiNeg);
				Assert::AreEqual(size_t(0), negPlan.governor.Find(coId)->level,
					L"negative control: coExternal losslessSteps=0 makes step 0->1 lossy so lower-order peer sheds first");
				Assert::AreEqual(size_t(1), negPlan.governor.Find(0x333)->level);
			}
		}

		// PROD-24: 4 Fast-Object edge paths:
		//   1. Multi-call ResolveAt idempotence under periodic-lattice rejection + FormatStatus() Wave-2 counters.
		//   2. HomographyPushforwardKinematics horizon degeneracy (|w| <= 1e-12 -> false; coasting fails closed).
		//   3. Wald SPRT confirmation & coasting termination (<= 200 ms open-air vs P8 occlusion preservation).
		//   4. IsPointOnHighContrastStaticStructure thin net/stanchion ridge protection vs uniform open-air control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Prod24_FastObjectResolveAtIdempotenceFormatStatusHorizonSprtAndNetRidge)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Prod24_FastObjectResolveAtIdempotenceFormatStatusHorizonSprtAndNetRidge)
		{
			using namespace FastObjects;
			Config cfg;
			cfg.enabled = true;
			CameraModel::Rect pic;
			pic.left = 0.0;
			pic.top = 0.0;
			pic.right = 1920.0;
			pic.bottom = 1080.0;
			constexpr double kDt = 1.0 / 60.0;

			// ---- Edge Path 1: Multi-call ResolveAt idempotence (causal + look-ahead) & non-corrupting confirmed state ----
			{
				TrajectoryTracker ledTrk;
				// Frames 0..4: 4 collinear co-moving LED ad-board glyphs (spacing 48 px, vx = 960 px/s).
				// Peek ResolveAt(1u) causally right after frame 1 (when winCount == 2, before 3-frame lattice check can run)
				// to prove causal peeking never prematurely latches resolveClutterEffectsApplied!
				for (int f = 0; f < 5; ++f)
				{
					const double t = static_cast<double>(f) * kDt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					for (int g = 0; g < 4; ++g)
					{
						BlobCandidate b;
						b.cx = static_cast<float>(300.0 + 48.0 * g + 960.0 * t);
						b.cy = 180.0f;
						b.radiusPx = 4.5f;
						b.areaHalfPx = 16.0f;
						b.flux = 28.0f;
						b.polarity = 1;
						b.peakSnr = 9.0f;
						b.intSnr = 14.0f;
						b.lumaIntSnr = 14.0f;
						obs.blobs[g] = b;
					}
					obs.blobCount = 4u;
					ledTrk.PushFrame(cfg, obs);
					if (f == 1)
					{
						FastObjectTrackSet causalPeek;
						Assert::IsTrue(ledTrk.ResolveAt(cfg, 1u, causalPeek));
						Assert::IsTrue(causalPeek.diag.causalMode);
						Assert::AreEqual(0u, ledTrk.LastPeriodicLatticeRejected());
					}
				}

				// Now frame 1 has look-ahead frames 2..4: non-causal ResolveAt(1u) must apply clutter effects once (not suppressed by causal peek!)
				FastObjectTrackSet rLook1A, rLook1B;
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 1u, rLook1A));
				const uint32_t latAfter1A = ledTrk.LastPeriodicLatticeRejected();
				Assert::IsTrue(latAfter1A >= 4u,
					L"causal peek at winCount==2 must not suppress subsequent look-ahead periodic-lattice clutter tally");
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 1u, rLook1B));
				Assert::AreEqual(latAfter1A, ledTrk.LastPeriodicLatticeRejected(),
					L"repeated non-causal ResolveAt(1u) must not double-increment LastPeriodicLatticeRejected()");

				FastObjectTrackSet r1, r2, r3;
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 2u, r1));
				const uint32_t latAfterR1 = ledTrk.LastPeriodicLatticeRejected();
				Assert::IsTrue(latAfterR1 >= latAfter1A + 4u);
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 2u, r2));
				const uint32_t latAfterR2 = ledTrk.LastPeriodicLatticeRejected();
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 2u, r3));
				const uint32_t latAfterR3 = ledTrk.LastPeriodicLatticeRejected();
				Assert::AreEqual(latAfterR1, latAfterR2,
					L"ResolveAt must stamp LastPeriodicLatticeRejected() and hotspot heat at most once per target frame");
				Assert::AreEqual(latAfterR1, latAfterR3);
				Assert::AreEqual(0u, r1.diag.validTracks);
				Assert::IsTrue(r1.diag.periodicLatticeRejected >= 4u);
				Assert::AreEqual(r1.count, r2.count, L"ResolveAt must be idempotent across repeated calls (count)");
				Assert::AreEqual(r1.count, r3.count);
				Assert::AreEqual(r1.diag.validTracks, r2.diag.validTracks);
				Assert::AreEqual(r1.diag.periodicLatticeRejected, r2.diag.periodicLatticeRejected,
					L"ResolveAt must return identical periodicLatticeRejected across repeated calls");
				Assert::AreEqual(r1.diag.periodicLatticeRejected, r3.diag.periodicLatticeRejected);

				// Now glyph 0 curves smoothly onto an independent descending ballistic trajectory while LEDs 1..3 vanish
				// (e.g. a ball that momentarily aligned with the ad-board plane): smooth 0.5*a*dt^2 onset keeps glyph 0
				// continuously associated to Track 0 itself (only 3 coasting LED tracks remain -> 0 periodic-lattice vetoes!),
				// proving repeated ResolveAt(2) calls above did NOT permanently clear tracks_[0].confirmed!
				for (int f = 5; f < 15; ++f)
				{
					const double t = static_cast<double>(f) * kDt;
					const double dtDiv = static_cast<double>(f - 4) * kDt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;
					BlobCandidate b;
					b.cx = static_cast<float>(300.0 + 960.0 * t);
					b.cy = static_cast<float>(180.0 + 0.5 * 2400.0 * dtDiv * dtDiv);
					b.radiusPx = 4.5f;
					b.areaHalfPx = 16.0f;
					b.flux = 28.0f;
					b.polarity = 1;
					b.peakSnr = 9.0f;
					b.intSnr = 14.0f;
					b.lumaIntSnr = 14.0f;
					obs.blobs[0] = b;
					obs.blobCount = 1u;
					ledTrk.PushFrame(cfg, obs);
				}
				FastObjectTrackSet diverged, divergedRepeat;
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 13u, diverged));
				const uint32_t priorObsAfterFirst = ledTrk.Prior().updates;
				Assert::IsTrue(priorObsAfterFirst >= 1u);
				Assert::IsTrue(ledTrk.ResolveAt(cfg, 13u, divergedRepeat));
				Assert::AreEqual(priorObsAfterFirst, ledTrk.Prior().updates,
					L"repeated ResolveAt(13u) must update SessionBallPrior at most once per target frame");
				Assert::AreEqual(1u, diverged.diag.validTracks,
					L"diverging solo track must retain Valid lock (earlier ResolveAt calls must not permanently corrupt state)");
				Assert::AreEqual(0u, diverged.diag.periodicLatticeRejected);

				// FormatStatus() Wave-2 counter emission vs zero omission negative control:
				FastObjectTrackSet zeroSet;
				zeroSet.hasFrame = true;
				zeroSet.mode = SchedulerMode::ActiveT1;
				zeroSet.abstainReason = AbstainReason::None;
				zeroSet.count = 1u;
				zeroSet.diag.validTracks = 1u;
				const std::string cleanStatus = zeroSet.FormatStatus();

				FastObjectTrackSet wave2Set = zeroSet;
				wave2Set.diag.periodicLatticeRejected = 4u;
				wave2Set.diag.bounceRestitutionAssociations = 2u;
				wave2Set.diag.sprtOccludedCoasts = 3u;
				wave2Set.diag.polarityFlipStitches = 1u;
				const std::string wave2Status = wave2Set.FormatStatus();
				Assert::AreNotEqual(cleanStatus, wave2Status,
					L"FormatStatus() must emit non-zero Wave-2 counters and omit them when zero");
				Assert::IsTrue(wave2Status.find("4") != std::string::npos &&
					wave2Status.find("2") != std::string::npos &&
					wave2Status.find("3") != std::string::npos,
					L"FormatStatus() must surface non-zero periodicLatticeRejected, bounceRestitutionAssociations, sprtOccludedCoasts, polarityFlipStitches");

				// Verify each individual Wave-2 counter changes FormatStatus() when non-zero vs zero:
				for (int which = 0; which < 4; ++which)
				{
					FastObjectTrackSet single = zeroSet;
					if (which == 0) single.diag.periodicLatticeRejected = 5u;
					if (which == 1) single.diag.bounceRestitutionAssociations = 6u;
					if (which == 2) single.diag.sprtOccludedCoasts = 7u;
					if (which == 3) single.diag.polarityFlipStitches = 8u;
					Assert::AreNotEqual(cleanStatus, single.FormatStatus(),
						L"every individual Wave-2 diagnostic counter must appear in FormatStatus() when > 0 and omit when 0");
				}
			}

			// ---- Edge Path 2: HomographyPushforwardKinematics horizon degeneracy & fail-closed coasting ----
			{
				CameraModel::Params hGood = IdentityHomography();
				double mx = 0.0, my = 0.0, mvx = 0.0, mvy = 0.0, maxOut = 0.0, mayOut = 0.0;
				Assert::IsTrue(HomographyPushforwardKinematics(
					hGood, 120.0, -80.0, 600.0, 300.0, 0.0, 500.0, mx, my, mvx, mvy, maxOut, mayOut),
					L"positive control: finite w = 1.0 homography pushforward succeeds");

				// Exact w == 0 and |w| == 5e-13 <= 1e-12 on the projective horizon line h[6]*x + h[7]*y + h[8] == w:
				CameraModel::Params hHorizon = IdentityHomography();
				hHorizon.type = CameraModel::ModelType::Homography;
				hHorizon.h[6] = -0.01; // at x = 100, h[6]*100 + h[8] = -1 + 1 = 0!
				hHorizon.h[7] = 0.0;
				hHorizon.h[8] = 1.0;
				Assert::IsFalse(HomographyPushforwardKinematics(
					hHorizon, 100.0, 40.0, 500.0, -200.0, 0.0, 400.0, mx, my, mvx, mvy, maxOut, mayOut),
					L"|w| == 0 on horizon must return false");
				Assert::IsFalse(HomographyPushforwardKinematics(
					hHorizon, 100.0 - 5e-11, 40.0, 500.0, -200.0, 0.0, 400.0, mx, my, mvx, mvy, maxOut, mayOut),
					L"|w| == 5e-13 <= 1e-12 near horizon must return false");

				// Drive TrajectoryTracker onto a confirmed coasting track (coastFrames > 0 so FastObjectTrajectory.cpp:2383
				// executes HomographyPushforwardKinematics!), then feed a horizon-degenerate camPrevToCur (0 <= |w| <= 1e-12)
				// with translation h[5] = +140.0 plus a decoy at unshifted y = 240 AND at picture centre (960, 540),
				// followed by look-ahead frame 6 so ResolveAt(5u) evaluates non-causally with non-vacuous assertions!
				TrajectoryTracker degTrk;
				for (int f = 0; f < 4; ++f)
				{
					const double t = static_cast<double>(f) * kDt;
					FrameObservation obs;
					obs.frameIndex = static_cast<uint64_t>(f);
					obs.timestampSec = t;
					obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
					obs.camPrevToCur = IdentityHomography();
					obs.camPrevUsable = true;
					obs.camSigmaPx = 0.2;
					obs.picture = pic;
					obs.valid = true;

					// Ball near x = 1060..1120 (relX = +100..+160), y = 240 (relY = -300, well away from centre 960, 540).
					BlobCandidate b;
					b.cx = static_cast<float>(1060.0 + 1200.0 * t);
					b.cy = 240.0f;
					b.radiusPx = 4.0f;
					b.areaHalfPx = 16.0f;
					b.flux = 30.0f;
					b.polarity = 1;
					b.peakSnr = 9.0f;
					b.intSnr = 14.0f;
					b.lumaIntSnr = 14.0f;
					obs.blobs[0] = b;
					obs.blobCount = 1u;
					degTrk.PushFrame(cfg, obs);
				}

				// Frame 4: 1 missed detection (blobCount = 0 -> coastFrames = 1, fittedFrameIndex = 3 at relFx = +160.0)!
				{
					FrameObservation obs4;
					obs4.frameIndex = 4u;
					obs4.timestampSec = 4.0 * kDt;
					obs4.dtFromPrevSec = kDt;
					obs4.camPrevToCur = IdentityHomography();
					obs4.camPrevUsable = true;
					obs4.camSigmaPx = 0.2;
					obs4.picture = pic;
					obs4.blobCount = 0u;
					obs4.valid = true;
					degTrk.PushFrame(cfg, obs4);
				}

				// Frame 5 (coasting track: trk.confirmed && trk.hasFittedState && trk.coastFrames == 1):
				// camPrevToCur puts relFx = 160.0 at w = +5e-13 (0 < |w| <= 1e-12 near projective horizon!) with h[5] = +220.0.
				//   - Unpatched HomographyPushforwardKinematics (if return value ignored) left fMy = relFy = -300 -> py = 240 (ignoring h[5])
				//     or at w = 0 snapped to (curCx, curCy) = (960, 540);
				//   - Unpatched CameraModel::Apply at w = 5e-13 divided by 5e-13 -> 10^14!
				//   - Patched code fails closed to guarded untransformed (relFx + curCx, relFy + curCy) = (1120, 240) with tight sVar
				//     and rejects distant decoys at (1160, 460) and (960, 540)!
				{
					FrameObservation obs5;
					obs5.frameIndex = 5u;
					obs5.timestampSec = 5.0 * kDt;
					obs5.dtFromPrevSec = kDt;
					obs5.camPrevToCur = IdentityHomography();
					obs5.camPrevToCur.type = CameraModel::ModelType::Homography;
					obs5.camPrevToCur.h[5] = 220.0;
					obs5.camPrevToCur.h[6] = -(1.0 - 5e-13) / 160.0; // at relX = 160.0, w = +5e-13 <= 1e-12!
					obs5.camPrevToCur.h[7] = 0.0;
					obs5.camPrevToCur.h[8] = 1.0;
					obs5.camPrevUsable = true;
					obs5.camSigmaPx = 0.2;
					obs5.picture = pic;
					obs5.valid = true;

					BlobCandidate decoyA{};
					decoyA.cx = 960.0f;
					decoyA.cy = 540.0f;
					decoyA.radiusPx = 4.0f;
					decoyA.areaHalfPx = 16.0f;
					decoyA.flux = 30.0f;
					decoyA.polarity = 1;
					decoyA.peakSnr = 9.0f;
					decoyA.intSnr = 14.0f;
					decoyA.lumaIntSnr = 14.0f;

					// Decoy at (1160, 240) — exact WLS-extrapolated position that an UNCHECKED HomographyPushforwardKinematics
					// false return (outX = relFx = 160, outVx = 1200, dtFit = 2*kDt -> px = 1120 + 40 = 1160, py = 240) would match,
					// whereas guarded fallback (px = 1120, py = 240, tight single-point sVar ~ 0.12 px^2, 40 px > gate) refuses it!
					BlobCandidate decoyUncheckedWls = decoyA;
					decoyUncheckedWls.cx = 1160.0f;
					decoyUncheckedWls.cy = 240.0f;

					obs5.blobs[0] = decoyA;
					obs5.blobs[1] = decoyUncheckedWls;
					obs5.blobCount = 2u;
					degTrk.PushFrame(cfg, obs5);
				}
				// Push look-ahead frame 6 (empty) so ResolveAt(5u) runs non-causally:
				{
					FrameObservation obs6;
					obs6.frameIndex = 6u;
					obs6.timestampSec = 6.0 * kDt;
					obs6.dtFromPrevSec = kDt;
					obs6.camPrevToCur = IdentityHomography();
					obs6.camPrevUsable = true;
					obs6.camSigmaPx = 0.2;
					obs6.picture = pic;
					obs6.blobCount = 0u;
					obs6.valid = true;
					degTrk.PushFrame(cfg, obs6);
				}

				FastObjectTrackSet degOut;
				Assert::IsTrue(degTrk.ResolveAt(cfg, 5u, degOut));
				Assert::IsFalse(degOut.diag.causalMode);
				Assert::AreEqual(0u, degOut.diag.validTracks,
					L"coasting track under near-horizon |w|==5e-13 homography must fail closed and reject unchecked-WLS / centre decoys");
			}

			// ---- Edge Path 3: Wald SPRT open-air termination (<= 200 ms) vs P8 player-mask occlusion coasting ----
			{
				Assert::IsTrue(WaldSprtConfirmBound() > 13.0);
				Assert::IsTrue(WaldSprtTerminateBound() < -4.5);

				auto runCoastScenario = [&](bool withP8Occlusion, FastObjectTrackSet& midCoastOut, FastObjectTrackSet& relockOut)
				{
					TrajectoryTracker trk;
					// 6 high-SNR frames (0..5) to push sprtLlr firmly to WaldSprtConfirmBound().
					for (int f = 0; f < 6; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.valid = true;

						BlobCandidate b;
						b.cx = static_cast<float>(400.0 + 1200.0 * t);
						b.cy = 400.0f;
						b.radiusPx = 4.0f;
						b.areaHalfPx = 16.0f;
						b.flux = 35.0f;
						b.polarity = 1;
						b.peakSnr = 10.0f;
						b.intSnr = 16.0f;
						b.lumaIntSnr = 16.0f;
						obs.blobs[0] = b;
						obs.blobCount = 1u;
						trk.PushFrame(cfg, obs);
					}

					// Frames 6..14 (9 frames = 150.0 ms <= 200 ms): zero detections (ball missing).
					// In open air: openAirMissLlr decays sprtLlr below WaldSprtTerminateBound() within <= 150 ms (< 200 ms!).
					// Along a static high-contrast net/goalpost horizontal ridge (hy = 200 for y = 400 at assocLumaScale = 2.0f):
					// IsPointOnHighContrastStaticStructure sets sprtOccluded = true (ln(0.85) = -0.16252 per miss, without P8's
					// 4-frame caught-ball retirement cap kOcclusionCoastSec), preserving the track across 150 ms to relock at frame 15!
					const int lw = 960, lh = 540;
					std::vector<float> luma(static_cast<size_t>(lw * lh), 0.25f);
					if (withP8Occlusion)
					{
						// High-contrast horizontal static net tape / crossbar along hy = 201..204 (|gy| = 0.30 >= 0.125 at hy = 200):
						for (int y = 201; y <= 204; ++y)
							for (int x = 0; x < lw; ++x)
								luma[static_cast<size_t>(y * lw + x)] = 0.85f;
					}

					for (int f = 6; f < 15; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.assocLumaCur = luma.data();
						obs.assocLumaW = lw;
						obs.assocLumaH = lh;
						obs.assocLumaScale = 2.0f;
						obs.blobCount = 0u;
						obs.valid = true;
						trk.PushFrame(cfg, obs);
					}
					Assert::IsTrue(trk.ResolveAt(cfg, 14u, midCoastOut));

					// Frames 15..16 (re-emergence within extended relock span 5 + 10 = 15, with 1-frame look-ahead):
					// A track that survived 9 occluded misses retains frame 5 + {15, 16} = 3 window samples (Valid lock at 15!),
					// whereas an open-air SPRT-terminated track only has {15, 16} = 2 unconfirmed samples (0 Valid tracks!).
					for (int f = 15; f <= 16; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.valid = true;
						BlobCandidate b;
						b.cx = static_cast<float>(400.0 + 1200.0 * t);
						b.cy = 400.0f;
						b.radiusPx = 4.0f;
						b.areaHalfPx = 16.0f;
						b.flux = 35.0f;
						b.polarity = 1;
						b.peakSnr = 10.0f;
						b.intSnr = 16.0f;
						b.lumaIntSnr = 16.0f;
						obs.blobs[0] = b;
						obs.blobCount = 1u;
						trk.PushFrame(cfg, obs);
					}
					Assert::IsTrue(trk.ResolveAt(cfg, 15u, relockOut));
				};

				FastObjectTrackSet openAirMid, openAirRelock;
				runCoastScenario(false, openAirMid, openAirRelock);
				Assert::AreEqual(0u, openAirMid.count,
					L"open-air unoccluded misses must decay sprtLlr below WaldSprtTerminateBound() within <= 200 ms");
				Assert::AreEqual(0u, openAirMid.diag.sprtOccludedCoasts);
				Assert::AreEqual(0u, openAirRelock.diag.validTracks,
					L"terminated open-air track cannot relock as an already-confirmed 1-frame Valid track");

				FastObjectTrackSet occMid, occRelock;
				runCoastScenario(true, occMid, occRelock);
				Assert::IsTrue(occMid.diag.sprtOccludedCoasts > 0u,
					L"SPRT static-structure occlusion must increment diag.sprtOccludedCoasts");
				Assert::AreEqual(1u, occRelock.diag.validTracks,
					L"SPRT occlusion protection must preserve the coasting track across 150 ms to relock as Valid");

				// Also verify P8 player-mask occlusion (CameraModel::Label::Object) directly increments sprtOccludedCoasts
				// within kOcclusionCoastSec (4 frames at 60p) and relocks cleanly on re-emergence:
				{
					TrajectoryTracker p8Trk;
					for (int f = 0; f < 6; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.valid = true;
						BlobCandidate b;
						b.cx = static_cast<float>(400.0 + 1200.0 * t);
						b.cy = 400.0f;
						b.radiusPx = 4.0f;
						b.areaHalfPx = 16.0f;
						b.flux = 35.0f;
						b.polarity = 1;
						b.peakSnr = 10.0f;
						b.intSnr = 16.0f;
						b.lumaIntSnr = 16.0f;
						obs.blobs[0] = b;
						obs.blobCount = 1u;
						p8Trk.PushFrame(cfg, obs);
					}
					const int gw = 120, gh = 68;
					std::vector<uint8_t> p8Labels(static_cast<size_t>(gw * gh), static_cast<uint8_t>(CameraModel::Label::Object));
					for (int f = 6; f < 10; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.blockLabels = p8Labels.data();
						obs.guardGridW = gw;
						obs.guardGridH = gh;
						obs.guardBlockSrcPx = 16.0;
						obs.blobCount = 0u;
						obs.valid = true;
						p8Trk.PushFrame(cfg, obs);
					}
					FastObjectTrackSet p8Coast;
					Assert::IsTrue(p8Trk.ResolveAt(cfg, 9u, p8Coast));
					Assert::IsTrue(p8Coast.diag.sprtOccludedCoasts > 0u,
						L"P8 player-mask occlusion must increment diag.sprtOccludedCoasts");
					Assert::AreEqual(1u, p8Coast.count);
				}
			}

			// ---- Edge Path 4: IsPointOnHighContrastStaticStructure thin net/stanchion ridge vs uniform low-contrast control ----
			{
				auto runNetRidgeScenario = [&](bool highContrastNet) -> uint32_t
				{
					TrajectoryTracker trk;
					for (int f = 0; f < 5; ++f)
					{
						const double t = static_cast<double>(f) * kDt;
						FrameObservation obs;
						obs.frameIndex = static_cast<uint64_t>(f);
						obs.timestampSec = t;
						obs.dtFromPrevSec = (f == 0) ? 0.0 : kDt;
						obs.camPrevToCur = IdentityHomography();
						obs.camPrevUsable = true;
						obs.camSigmaPx = 0.2;
						obs.picture = pic;
						obs.valid = true;

						BlobCandidate b;
						b.cx = static_cast<float>(500.0 + 1200.0 * t); // at f=5 (t=5/60): predX = 600.0 -> half-res hx = 300
						b.cy = 360.0f;                                 // half-res hy = 180
						b.radiusPx = 4.0f;
						b.areaHalfPx = 16.0f;
						b.flux = 32.0f;
						b.polarity = 1;
						b.peakSnr = 9.5f;
						b.intSnr = 15.0f;
						b.lumaIntSnr = 15.0f;
						obs.blobs[0] = b;
						obs.blobCount = 1u;
						trk.PushFrame(cfg, obs);
					}

					// Frame 5: ball crosses x = 600.0, y = 360.0 (working luma hx = 300, hy = 180 at assocLumaScale = 2.0f).
					const int lw = 960, lh = 540;
					std::vector<float> luma(static_cast<size_t>(lw * lh), 0.25f);
					if (highContrastNet)
					{
						// Vertical bright net/stanchion cord creating |gx| = 0.5 * |0.85 - 0.25| = 0.30 >= 0.125 around hx = 300!
						for (int y = 0; y < lh; ++y)
							for (int x = 301; x <= 305; ++x)
								luma[static_cast<size_t>(y * lw + x)] = 0.85f;
					}

					FrameObservation missObs;
					missObs.frameIndex = 5u;
					missObs.timestampSec = 5.0 * kDt;
					missObs.dtFromPrevSec = kDt;
					missObs.camPrevToCur = IdentityHomography();
					missObs.camPrevUsable = true;
					missObs.camSigmaPx = 0.2;
					missObs.picture = pic;
					missObs.assocLumaCur = luma.data();
					missObs.assocLumaW = lw;
					missObs.assocLumaH = lh;
					missObs.assocLumaScale = 2.0f;
					missObs.blobCount = 0u;
					missObs.valid = true;
					trk.PushFrame(cfg, missObs);

					FastObjectTrackSet out;
					Assert::IsTrue(trk.ResolveAt(cfg, 5u, out));
					return out.diag.sprtOccludedCoasts;
				};

				const uint32_t ridgeCoasts = runNetRidgeScenario(true);
				const uint32_t openAirCoasts = runNetRidgeScenario(false);
				Assert::IsTrue(ridgeCoasts > 0u,
					L"high-contrast thin static net/stanchion ridge must protect occluded coasting (sprtOccludedCoasts > 0)");
				Assert::AreEqual(0u, openAirCoasts,
					L"negative control: uniform low-contrast open air must grant zero sprtOccludedCoasts");
			}
		}

		// PROD-25: Real SkeletonModule / OverloadArbiter -> OverloadStep::TdStepDown with TdHostConnection in Mode::On
		// (including activeLead == 0!), verifying tdFullTier > 0 at activeLead == 0, TdHostConnection::EffectiveTier()
		// stepping Full -> ReducedAnchor -> LocalPeaksOnly -> OffBudget, healthy-host negative control staying Full,
		// AND single-frame 22.0 ms render spike vs 1/8 EWMA (9.75 ms < 16.67 ms) setting renderBudgetExceeded = true.
		BEGIN_TEST_METHOD_ATTRIBUTE(Prod25_TdHostConnectionOverloadStepDownAndSingleFrameRenderSpike)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Prod25_TdHostConnectionOverloadStepDownAndSingleFrameRenderSpike)
		{
			namespace RE = RendererExtension;
			P2AuditScopedVramReset vramGuard;

			// Declare captured stack locals BEFORE hubGuard so ~hubGuard destroys SkeletonModule first (LIFO).
			const P2AuditScopedCfgFile cfgFile(
				"[vprenderer]\n"
				"vp_pipeline_original_pathway: false\n"
				"[vpv.skeleton]\n"
				"analysis_lane: on\n");
			uint64_t clockUs = 1000000ull;
			P2AuditScopedHubReset hubGuard;
			Vpv::Skeleton::SkeletonModule* skPtr = new Vpv::Skeleton::SkeletonModule(
				[&cfgFile](ConfigFile& c) { return c.Load(cfgFile.cfgPath, ConfigFile::ReadPolicy::Fresh); },
				[&clockUs]() { return clockUs; });
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(skPtr));
			Vpv::Skeleton::SkeletonModule& sk = *skPtr;
			Vpv::Resync::ResyncExtension resync;

			struct HostBundle
			{
				VpResync::Shadow resyncShadow;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding resyncBind;
				FrameAnalysis::Store store;
				P2AuditScopedTapStore tapGuard;
				std::shared_ptr<Vpv::Capture::SourceRing> ring;
				P2AuditScopedSourceRingFeed ringGuard;
				TdV2::TdHostConnection td;

				HostBundle()
					: resyncBind(this, resyncShadow, resyncDrive)
					, store(FrameAnalysis::RingDepth(4, 4))
					, tapGuard(this, &store)
					, ring(std::make_shared<Vpv::Capture::SourceRing>())
					, ringGuard(this, ring)
				{
				}
				~HostBundle()
				{
					td.Release(nullptr);
				}
			};

			HostBundle hostOver, hostHealthy, hostSpike;

			struct ScopedSkeletonHostLifecycle
			{
				Vpv::Skeleton::SkeletonModule* sk = nullptr;
				Vpv::Resync::ResyncExtension* rs = nullptr;
				std::vector<const void*> hosts;
				~ScopedSkeletonHostLifecycle()
				{
					if (!sk)
						return;
					for (size_t i = 0; i < hosts.size(); ++i)
					{
						RE::LifecycleFacts gr;
						gr.host = hosts[i];
						gr.kind = RE::Lifecycle::GpuReleased;
						sk->OnLifecycle(gr);
						if (rs) rs->OnLifecycle(gr);
						RE::LifecycleFacts sd;
						sd.host = hosts[i];
						sd.kind = RE::Lifecycle::Shutdown;
						sk->OnLifecycle(sd);
						if (rs) rs->OnLifecycle(sd);
					}
				}
			} lifeGuard{ &sk, &resync, { &hostOver, &hostHealthy, &hostSpike } };

			std::vector<uint16_t> lumaPlane(320u * 180u, static_cast<uint16_t>(256u << 6));
			auto deliverTap = [&](const void* h, uint64_t seq)
			{
				VpSkeleton::SourceFrameView v;
				v.seq = seq;
				v.luma = lumaPlane.data();
				v.width = 320u;
				v.height = 180u;
				v.strideSamples = 320u;
				v.msbShift = 6u;
				v.sourceBits = 10u;
				VpFrameAnalysis::SourceFrameTap::Deliver(h, v);
			};

			auto initHost = [&](const void* h)
			{
				RE::LifecycleFacts gc;
				gc.host = h;
				gc.kind = RE::Lifecycle::GpuCreated;
				resync.OnLifecycle(gc);
				sk.OnLifecycle(gc);

				RE::LifecycleFacts sa;
				sa.host = h;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.code = 0;
				sa.value = 0.0;
				resync.OnLifecycle(sa);
				sk.OnLifecycle(sa);

				RE::QueueFacts q;
				q.host = h;
				q.kind = RE::QueueEvent::Flush;
				q.generation = 1;
				q.frames = 8;
				q.text = "start";
				resync.OnQueue(q);
				sk.OnQueue(q);
			};

			initHost(&hostOver);
			initHost(&hostHealthy);
			initHost(&hostSpike);

			VpvRenderer::Fields onFields;
			onFields.temporalDetail = "on";
			TdHostTestSupport::RecordingProducts productsOver, productsHealthy, productsSpike;

			auto makeTdFrame = [&](HostBundle& hb, uint64_t seq, TdHostTestSupport::RecordingProducts& prods)
			{
				prods.p15[seq] = TdHostTestSupport::P15Record(seq, QualityPattern::FrameRole::Peak, true);
				prods.p16[seq] = TdHostTestSupport::P16Entry(seq, 1.25, 8.0, 0x1000u + static_cast<uint32_t>(seq));
				TdV2::TdHostConnection::Frame tf;
				tf.settings = &onFields;
				tf.originalPathway = false;
				tf.host = &hb;
				tf.seq = seq;
				tf.width = 1920;
				tf.height = 1080;
				tf.timeUs = static_cast<int64_t>(seq) * 40000;
				tf.demand = &sk;
				tf.products = &prods;
				tf.backwardOnly = true; // activeLead == 0 (H3 backward-only)!
				tf.lookaheadFrames = 0;
				return tf;
			};

			auto stepFrame = [&](HostBundle& hb, int64_t seq, uint64_t beginUs, uint64_t renderUs,
				double rateHz, RenderAhead::Presenter& pres, TdHostTestSupport::RecordingProducts& prods)
			{
				RE::IngressContext ic;
				ic.host = &hb;
				ic.seq = seq;
				ic.queueGeneration = 1;
				ic.stateKey = 0x1000;
				ic.formatKey = 7;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1000;
				ic.ticksPerSecond = static_cast<int64_t>(std::llround(rateHz * 1000.0));
				ic.measuredRateHz = rateHz;
				resync.OnIngress(ic);
				if (seq == 1)
					deliverTap(&hb, 1u);
				deliverTap(&hb, static_cast<uint64_t>(seq) + 1u);

				clockUs = beginUs;
				RE::FrameContext ec;
				ec.host = &hb;
				ec.phase = RE::FramePhase::Entrance;
				ec.seq = seq;
				ec.captureRateHz = rateHz;
				resync.OnFrame(ec);
				sk.OnFrame(ec);

				// NoteTemporalDetailHost runs in PlanEntrance before render finishes:
				hb.td.OnFrame(makeTdFrame(hb, static_cast<uint64_t>(seq), prods));

				RE::FrameContext bc;
				bc.host = &hb;
				bc.phase = RE::FramePhase::Begin;
				bc.seq = seq;
				resync.OnFrame(bc);
				sk.OnFrame(bc);

				clockUs = beginUs + renderUs;
				RE::FrameContext ac;
				ac.host = &hb;
				ac.phase = RE::FramePhase::AfterRender;
				ac.seq = seq;
				sk.OnFrame(ac);
				(void)sk.NoteRenderOnlyMs(&hb, static_cast<uint64_t>(seq), static_cast<double>(renderUs) / 1000.0);

				const double nowSec = static_cast<double>(clockUs) / 1e6;
				RE::FrameContext apc;
				apc.host = &hb;
				apc.seq = seq;
				apc.phase = RE::FramePhase::AfterPresent;
				RE::PresentContext pc;
				pc.kind = RE::AfterPresentKind::AfterLastExtra;
				pc.rendered = true;
				pc.submitted = true;
				pc.presenter = &pres;
				pc.now = nowSec;
				sk.OnAfterPresent(apc, pc);
			};

			// ---- Part 1: OverloadArbiter -> TdStepDown with activeLead == 0 & TdHostConnection::EffectiveTier() ----
			RenderAhead::Presenter presOver, presHealthy;
			presOver.extrasConfiguredForArbiter = true;
			presHealthy.extrasConfiguredForArbiter = true;

			std::vector<TdV2::TdTier> seenTiers;
			bool sawTdStepDown = false;

			// 25 Hz (40,000 us period, usable = 36 ms): hostOver takes 39 ms (> 36 ms -> u > 1.0),
			// hostHealthy takes 8 ms (< 32.4 ms -> u < 0.90).
			for (int64_t seq = 1; seq <= 260; ++seq)
			{
				const uint64_t beginUs = 1000000ull + static_cast<uint64_t>(seq) * 40000ull;
				stepFrame(hostOver, seq, beginUs, 39000ull, 25.0, presOver, productsOver);
				stepFrame(hostHealthy, seq, beginUs, 8000ull, 25.0, presHealthy, productsHealthy);

				Assert::AreEqual(0, hostOver.td.ActiveHorizonLeadE(),
					L"backwardOnly=true must keep activeLead == 0 throughout TdStepDown test");

				const VpSkeleton::OverloadState* stOver = sk.OverloadStateOf(&hostOver);
				const VpSkeleton::OverloadState* stHealthy = sk.OverloadStateOf(&hostHealthy);
				Assert::IsNotNull(stOver);
				Assert::IsNotNull(stHealthy);

				if (seq == 2)
				{
					// Even with activeLead == 0, TD Mode::On MUST declare tdFullTier > 0 (Full = 3) so TdStepDown engages!
					Assert::IsTrue(stOver->tdTier > 0u,
						L"PROD-25: Mode::On at activeLead == 0 must still declare tdFullTier > 0 to OverloadArbiter");
					Assert::AreEqual(static_cast<int>(TdV2::TdTier::Full), static_cast<int>(hostOver.td.EffectiveTier()));
				}

				if (stOver->step == VpSkeleton::OverloadStep::TdStepDown)
					sawTdStepDown = true;

				const TdV2::TdTier curEff = hostOver.td.EffectiveTier();
				if (seenTiers.empty() || seenTiers.back() != curEff)
					seenTiers.push_back(curEff);

				// Healthy negative control: never steps down, stays OverloadStep::None and TdTier::Full!
				Assert::IsTrue(stHealthy->step == VpSkeleton::OverloadStep::None,
					L"negative control: healthy host must remain at OverloadStep::None");
				Assert::AreEqual(static_cast<int>(TdV2::TdTier::Full), static_cast<int>(hostHealthy.td.EffectiveTier()),
					L"negative control: healthy host must remain at TdTier::Full");
			}

			Assert::IsTrue(sawTdStepDown,
				L"OverloadArbiter must enter OverloadStep::TdStepDown even when activeLead == 0");
			// F25 (AUDIT-3-8-A §5 granted): TD steps down across 3 tiers (Full -> ReducedAnchor -> LocalPeaksOnly) and never OffBudget.
			Assert::AreEqual(size_t(3), seenTiers.size(),
				L"TdHostConnection::EffectiveTier() must step through 3 tiers Full -> ReducedAnchor -> LocalPeaksOnly");
			Assert::AreEqual(static_cast<int>(TdV2::TdTier::Full), static_cast<int>(seenTiers[0]));
			Assert::AreEqual(static_cast<int>(TdV2::TdTier::ReducedAnchor), static_cast<int>(seenTiers[1]));
			Assert::AreEqual(static_cast<int>(TdV2::TdTier::LocalPeaksOnly), static_cast<int>(seenTiers[2]));

			// ---- Part 2: Single-frame 22.0 ms render spike vs 1/8 EWMA lag (9.75 ms < 16.67 ms) ----
			{
				constexpr double kPeriodMs = 16.67;
				constexpr double kRateHz = 1000.0 / kPeriodMs;
				RenderAhead::Presenter presSpike;

				// 8 steady 8.0 ms frames: EWMA settles at exactly 8.0 ms.
				for (int64_t seq = 1; seq <= 8; ++seq)
				{
					const uint64_t beginUs = 20000000ull + static_cast<uint64_t>(seq) * 16670ull;
					stepFrame(hostSpike, seq, beginUs, 8000ull, kRateHz, presSpike, productsSpike);
				}

				double periodSnap = 0.0, ewmaSnap = 0.0, budgetSnap = 0.0;
				bool measuredSnap = false;
				Assert::IsTrue(sk.SlotBudgetSnapshotOf(&hostSpike, periodSnap, ewmaSnap, budgetSnap, measuredSnap));
				Assert::IsTrue(measuredSnap);
				Assert::AreEqual(kPeriodMs, periodSnap, 1e-3);
				Assert::AreEqual(8.0, ewmaSnap, 1e-6, L"8 steady 8.0 ms frames must converge EWMA to 8.0 ms");

				// Frame 9: single 22.0 ms spike (> 16.67 ms period)!
				{
					const int64_t spikeSeq = 9;
					const uint64_t beginUs = 20000000ull + static_cast<uint64_t>(spikeSeq) * 16670ull;
					RE::IngressContext ic;
					ic.host = &hostSpike;
					ic.seq = spikeSeq;
					ic.queueGeneration = 1;
					ic.stateKey = 0x1000;
					ic.formatKey = 7;
					ic.frameCounter = spikeSeq;
					ic.timestamp = spikeSeq * 1000;
					ic.ticksPerSecond = static_cast<int64_t>(std::llround(kRateHz * 1000.0));
					ic.measuredRateHz = kRateHz;
					resync.OnIngress(ic);
					deliverTap(&hostSpike, static_cast<uint64_t>(spikeSeq) + 1u);

					clockUs = beginUs;
					RE::FrameContext ec;
					ec.host = &hostSpike;
					ec.phase = RE::FramePhase::Entrance;
					ec.seq = spikeSeq;
					ec.captureRateHz = kRateHz;
					resync.OnFrame(ec);
					sk.OnFrame(ec);

					RE::FrameContext bc;
					bc.host = &hostSpike;
					bc.phase = RE::FramePhase::Begin;
					bc.seq = spikeSeq;
					resync.OnFrame(bc);
					sk.OnFrame(bc);

					clockUs = beginUs + 22000ull; // 22.0 ms single-frame spike!
					RE::FrameContext ac;
					ac.host = &hostSpike;
					ac.phase = RE::FramePhase::AfterRender;
					ac.seq = spikeSeq;
					sk.OnFrame(ac);
					(void)sk.NoteRenderOnlyMs(&hostSpike, static_cast<uint64_t>(spikeSeq), 22.0);

					RE::FrameContext apc;
					apc.host = &hostSpike;
					apc.seq = spikeSeq;
					apc.phase = RE::FramePhase::AfterPresent;
					RE::PresentContext pc;
					pc.kind = RE::AfterPresentKind::AfterLastExtra;
					pc.rendered = true;
					pc.submitted = true;
					pc.presenter = &presSpike;
					pc.now = static_cast<double>(clockUs) / 1e6;
					sk.OnAfterPresent(apc, pc);
				}

				// Negative control: 1/8 EWMA is 8.0 + (22.0 - 8.0)/8.0 = 9.75 ms < 16.67 ms (EWMA misses the single-frame spike!).
				Assert::IsTrue(sk.SlotBudgetSnapshotOf(&hostSpike, periodSnap, ewmaSnap, budgetSnap, measuredSnap));
				Assert::AreEqual(9.75, ewmaSnap, 1e-6, L"1/8 EWMA after one 22.0 ms spike from 8.0 ms must equal 9.75 ms");
				Assert::IsFalse(ewmaSnap > periodSnap,
					L"negative control: naive (ewmaRenderMs > periodMs) is 9.75 > 16.67 == false and misses the spike");

				const Vpv::Skeleton::SkeletonModule::TimingFeed tf = sk.TimingFeedOf(&hostSpike);
				Assert::AreEqual(22.0, tf.lastRenderOnlyMs, 1e-6);
				Assert::AreEqual(22.0, tf.lastNotedMs, 1e-6);
				Assert::IsTrue(tf.lastMissed, L"single-frame duration 22.0 ms > 16.67 ms period must mark lastMissed");

				// Directly query SkeletonModule::LastFrameRenderMsOf (the exact IExternalDemand API NoteTemporalDetailHost calls):
				double demandSingleMs = 0.0;
				Assert::IsTrue(sk.LastFrameRenderMsOf(&hostSpike, demandSingleMs),
					L"PROD-25: SkeletonModule::LastFrameRenderMsOf must report the latest R1-filtered single-frame render duration");
				Assert::AreEqual(22.0, demandSingleMs, 1e-6,
					L"PROD-25: LastFrameRenderMsOf must return exact 22.0 ms single-frame spike (vs 9.75 ms EWMA)");

				// Follow the 22.0 ms new-source-frame spike with a cheap 0.20 ms cadence-repeat present:
				// R1 filtering in SlotBudgetFeed must preserve 22.0 ms rather than letting cadence repeats erase the spike!
				{
					clockUs += 200ull; // 0.20 ms cadence repeat
					RE::FrameContext apRep;
					apRep.host = &hostSpike;
					apRep.seq = 9;
					apRep.phase = RE::FramePhase::AfterPresent;
					RE::PresentContext pcRep;
					pcRep.kind = RE::AfterPresentKind::AfterLastExtra;
					pcRep.rendered = true;
					pcRep.cadenceRepeat = true;
					pcRep.submitted = true;
					pcRep.presenter = &presSpike;
					pcRep.now = static_cast<double>(clockUs) / 1e6;
					sk.OnAfterPresent(apRep, pcRep);
				}
				double postRepeatSingleMs = 0.0;
				Assert::IsTrue(sk.LastFrameRenderMsOf(&hostSpike, postRepeatSingleMs));
				Assert::AreEqual(22.0, postRepeatSingleMs, 1e-6,
					L"PROD-25: cadence-repeat presents must not clobber LastFrameRenderMsOf's 22.0 ms source-frame spike");

				// Verify NoteTemporalDetailHost in LvrHostSubsystemBridges.cpp prioritizes demand->LastFrameRenderMsOf:
				const std::string bridgesSrc = P2AuditStripCr(
					SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "src/VP-V/host/LvrHostSubsystemBridges.cpp"));
				const std::string tdBridgeBlock = P2AuditSliceBetween(
					bridgesSrc,
					"void VpvHostAccess::ImplState::NoteTemporalDetailHost",
					"void VpvHostAccess::ImplState::ResetLowLatencyState");
				Assert::IsFalse(tdBridgeBlock.empty());
				Assert::IsTrue(tdBridgeBlock.find("demand->LastFrameRenderMsOf(this, demandSingleMs)") != std::string::npos,
					L"NoteTemporalDetailHost must query demand->LastFrameRenderMsOf");
				Assert::IsTrue(tdBridgeBlock.find("f.renderBudgetExceeded = (renderMs > periodMs);") == std::string::npos,
					L"NoteTemporalDetailHost must not drive renderBudgetExceeded from 1/8 EWMA renderMs");

				// Negative control on TdHostConnection::OnFrame: feeding EWMA (9.75 ms <= 16.67 ms -> false) stays above H4 LateCarry,
				// whereas feeding LastFrameRenderMsOf (22.0 ms > 16.67 ms -> true) drives UnifiedHorizonLadder immediately to LateCarryH4!
				TdV2::TdHostConnection::Frame nextTd = makeTdFrame(hostSpike, 10u, productsSpike);
				nextTd.backwardOnly = false;
				nextTd.lookaheadFrames = 4;
				nextTd.renderBudgetExceeded = (ewmaSnap > periodSnap);
				Assert::IsFalse(nextTd.renderBudgetExceeded);
				hostSpike.td.OnFrame(nextTd);
				Assert::AreNotEqual(static_cast<int>(TdV2::HorizonLevel::LateCarryH4),
					static_cast<int>(hostSpike.td.LastHorizonDecision().level),
					L"negative control: 9.75 ms EWMA fails to trigger LateCarryH4");

				nextTd.seq = 11u;
				nextTd.renderBudgetExceeded = (postRepeatSingleMs > periodSnap);
				Assert::IsTrue(nextTd.renderBudgetExceeded);
				hostSpike.td.OnFrame(nextTd);
				Assert::AreEqual(static_cast<int>(TdV2::HorizonLevel::LateCarryH4),
					static_cast<int>(hostSpike.td.LastHorizonDecision().level),
					L"PROD-25: single-frame 22.0 ms > 16.67 ms spike from LastFrameRenderMsOf must drive LateCarryH4");
			}
		}

		// TEST-24(c): Pin Stage 0 tdHost.Release (for both GpuReleased and PathwaySwitchOriginal, strictly before
		// Stage 2 worker teardown and Stage 3 post-worker GPU / device release) and Stage 4 "scratch_arena" clearance
		// in LvrHostTeardown.cpp.
		BEGIN_TEST_METHOD_ATTRIBUTE(Test24c_HostTeardownPinsStage0TdReleaseAndStage4ScratchArenaClearance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test24c_HostTeardownPinsStage0TdReleaseAndStage4ScratchArenaClearance)
		{
			const std::string root = SettingsTestSupport::RepoRoot();
			const std::string teardown = P2AuditStripCppComments(P2AuditStripCr(
				SettingsTestSupport::ReadFile(root + "src/VP-V/host/LvrHostTeardown.cpp")));
			Assert::IsFalse(teardown.empty(), L"LvrHostTeardown.cpp must be readable");

			const size_t posStage0 = teardown.find("void Stage0_StopAsyncDemands(TeardownContext& ctx)");
			const size_t posStage1 = teardown.find("void Stage1_PreHubHostResources(TeardownContext& ctx)");
			const size_t posStage2 = teardown.find("void Stage2_HubFanOut(TeardownContext& ctx)");
			const size_t posStage3 = teardown.find("void Stage3_PostWorkerHostGpu(TeardownContext& ctx)");
			const size_t posStage4 = teardown.find("void Stage4_FallbackAndStatus(TeardownContext& ctx)");
			const size_t posStage5 = teardown.find("void Stage5_ShaderCacheAndHubForget(TeardownContext& ctx)");
			Assert::IsTrue(posStage0 != std::string::npos && posStage1 != std::string::npos &&
				posStage2 != std::string::npos && posStage3 != std::string::npos &&
				posStage4 != std::string::npos && posStage5 != std::string::npos);
			Assert::IsTrue(posStage0 < posStage1 && posStage1 < posStage2 &&
				posStage2 < posStage3 && posStage3 < posStage4 && posStage4 < posStage5,
				L"Stage 0..5 definitions must stay in strict monotonic stage order");

			const std::string stage0Fn = P2AuditExtractBraceBlock(teardown, "void Stage0_StopAsyncDemands(TeardownContext& ctx)");
			const std::string gpuRelBlock = P2AuditExtractBraceBlock(stage0Fn, "if (ctx.reason == TeardownReason::GpuReleased)");
			const std::string pathwayOrigBlock = P2AuditExtractBraceBlock(stage0Fn, "if (ctx.reason == TeardownReason::PathwaySwitchOriginal)");
			Assert::IsFalse(stage0Fn.empty(), L"Stage 0 balanced-brace body must extract cleanly");
			Assert::IsFalse(gpuRelBlock.empty(), L"Stage 0 GpuReleased block must exist");
			Assert::IsFalse(pathwayOrigBlock.empty(), L"Stage 0 PathwaySwitchOriginal block must exist");
			Assert::IsTrue(gpuRelBlock.find("s->tdHost.Release(") != std::string::npos,
				L"TEST-24(c): Stage 0 GpuReleased must call s->tdHost.Release(...) before worker/device teardown");
			Assert::IsTrue(pathwayOrigBlock.find("s->tdHost.Release(") != std::string::npos,
				L"TEST-24(c): Stage 0 PathwaySwitchOriginal must call s->tdHost.Release(...) before pathway step-down");

			// Negative control: commented-out s->tdHost.Release(...) must fail after comment stripping.
			{
				const std::string commentedOut = P2AuditStripCppComments(
					"void Stage0_StopAsyncDemands(TeardownContext& ctx) {\n"
					"  if (ctx.reason == TeardownReason::GpuReleased) {\n"
					"    // s->tdHost.Release(activeGpu);\n"
					"  }\n"
					"  if (ctx.reason == TeardownReason::PathwaySwitchOriginal) {\n"
					"    /* s->tdHost.Release(activeGpu); */\n"
					"  }\n"
					"}\n");
				const std::string negStage0 = P2AuditExtractBraceBlock(commentedOut, "void Stage0_StopAsyncDemands(TeardownContext& ctx)");
				const std::string negGpuRel = P2AuditExtractBraceBlock(negStage0, "if (ctx.reason == TeardownReason::GpuReleased)");
				const std::string negPathway = P2AuditExtractBraceBlock(negStage0, "if (ctx.reason == TeardownReason::PathwaySwitchOriginal)");
				Assert::IsFalse(negGpuRel.empty());
				Assert::IsFalse(negPathway.empty());
				Assert::IsTrue(negGpuRel.find("s->tdHost.Release(") == std::string::npos,
					L"negative control: line-commented s->tdHost.Release(...) must not satisfy Stage 0 GpuReleased check");
				Assert::IsTrue(negPathway.find("s->tdHost.Release(") == std::string::npos,
					L"negative control: block-commented s->tdHost.Release(...) must not satisfy Stage 0 PathwaySwitchOriginal check");
			}

			// Negative control: Stage 2 / Stage 3 must NOT hold the sole tdHost.Release (it must happen in Stage 0 before HubFanOut).
			const std::string stage2Fn = P2AuditExtractBraceBlock(teardown, "void Stage2_HubFanOut(TeardownContext& ctx)");
			const std::string stage3Fn = P2AuditExtractBraceBlock(teardown, "void Stage3_PostWorkerHostGpu(TeardownContext& ctx)");
			Assert::IsFalse(stage2Fn.empty());
			Assert::IsFalse(stage3Fn.empty());
			Assert::IsTrue(stage2Fn.find("RendererExtension::NotifyLifecycle(RendererExtension::Lifecycle::GpuReleased") != std::string::npos);
			Assert::IsTrue(stage3Fn.find("ReleasePostWorkerHostGpu(*s);") != std::string::npos);
			Assert::IsTrue(stage2Fn.find("tdHost.Release(") == std::string::npos,
				L"negative control: tdHost.Release must execute in Stage 0 prior to Stage 2 HubFanOut");

			// Stage 4 explicit "scratch_arena" fallback release pin:
			const std::string stage4Fn = P2AuditExtractBraceBlock(teardown, "void Stage4_FallbackAndStatus(TeardownContext& ctx)");
			Assert::IsFalse(stage4Fn.empty());
			const size_t posScratchToken = stage4Fn.find("\"scratch_arena\"");
			const size_t posReleaseCall = stage4Fn.find("s->ReleaseFallback(id);", posScratchToken);
			Assert::IsTrue(posScratchToken != std::string::npos && posReleaseCall != std::string::npos,
				L"TEST-24(c): Stage 4 must explicitly clear \"scratch_arena\" via s->ReleaseFallback(id)");

			// Authoritative kHostTeardownTable order pin (Stage 0 precedes Stage 2, Stage 3, and Stage 4):
			const std::string tableBlock = P2AuditSliceBetween(
				teardown,
				"kHostTeardownTable[kHostTeardownStageCount]",
				"static_assert(kHostTeardownTable[0]");
			Assert::IsFalse(tableBlock.empty());
			const size_t t0 = tableBlock.find("TeardownStage::StopAsyncDemands");
			const size_t t2 = tableBlock.find("TeardownStage::HubFanOut");
			const size_t t3 = tableBlock.find("TeardownStage::PostWorkerHostGpu");
			const size_t t4 = tableBlock.find("TeardownStage::FallbackAndStatus");
			Assert::IsTrue(t0 != std::string::npos && t2 != std::string::npos &&
				t3 != std::string::npos && t4 != std::string::npos);
			Assert::IsTrue(t0 < t2 && t2 < t3 && t3 < t4,
				L"kHostTeardownTable must execute Stage 0 StopAsyncDemands before Stage 2 HubFanOut, Stage 3 PostWorkerHostGpu, and Stage 4 FallbackAndStatus");
		}

		// SEAM-28: Forward running-pathway changes immediately across RendererAbiBridgeT / IVideoRenderer via
		// VpvCalls::SyncRunningPathway ("sync_running_pathway:original" / "sync_running_pathway:vpv"), with
		// null & unattached renderer negative controls and RAII RunningPathway restoration.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam28_SyncRunningPathwayForwardsAcrossAbiBridgeImmediately)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam28_SyncRunningPathwayForwardsAcrossAbiBridgeImmediately)
		{
			P2AuditScopedRunningPathway pathwayGuard;
			Vpv::RunningPathway::Store(false);
			Assert::IsFalse(Vpv::RunningPathway::Original());

			P2AuditAbiBridgeHost bridgeHost;
			Vpv::RendererAbiBridgeT<P2AuditAbiBridgeHost> bridge(bridgeHost);
			P2AuditPlainRenderer attachedRenderer;
			attachedRenderer.offer = &bridge;

			// 1. Negative controls: nullptr renderer and unattached renderer (offer == nullptr) leave bridge untouched.
			P2AuditPlainRenderer unattachedRenderer;
			unattachedRenderer.offer = nullptr;
			VpvCalls::SyncRunningPathway(nullptr, true);
			VpvCalls::SyncRunningPathway(&unattachedRenderer, true);
			Assert::AreEqual(size_t(0), bridgeHost.calls.size(),
				L"negative control: null or unbridged renderer must emit zero bridge commands");
			Assert::IsTrue(unattachedRenderer.queryCount >= 1,
				L"unbridged renderer was queried for IVpvModules and safely declined");
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"negative control: declined unbridged call must not mutate bridge host state");

			// 2. Negative control: attached renderer with unattachedOriginalLock == true refuses command via HandleSyncModuleCommand!
			static const void* s_lastNotifiedHost = nullptr;
			static int s_notifyCalls = 0;
			static bool s_lastNotifiedOriginal = false;
			s_lastNotifiedHost = nullptr;
			s_notifyCalls = 0;
			s_lastNotifiedOriginal = false;
			struct ScopedPathwaySink
			{
				ScopedPathwaySink()
				{
					Vpv::RunningPathway::SetHostPathwaySink([](const void* host, bool orig) {
						s_lastNotifiedHost = host;
						s_lastNotifiedOriginal = orig;
						++s_notifyCalls;
					});
				}
				~ScopedPathwaySink()
				{
					Vpv::RunningPathway::SetHostPathwaySink(nullptr);
				}
			} sinkGuard;

			bridgeHost.unattachedLocked = true;
			Assert::IsFalse(VpvCalls::SyncRunningPathway(&attachedRenderer, true),
				L"negative control: unattachedOriginalLock must reject sync_running_pathway");
			Assert::IsFalse(Vpv::RunningPathway::Original());
			Assert::AreEqual(0, s_notifyCalls);

			// 3. Attached liveRenderer executes real HandleSyncModuleCommand + NotifyHostPathway immediately.
			bridgeHost.unattachedLocked = false;
			bridgeHost.calls.clear();
			Assert::IsTrue(VpvCalls::SyncRunningPathway(&attachedRenderer, true));
			Assert::AreEqual(size_t(1), bridgeHost.calls.size());
			Assert::AreEqual(std::string("InvokeModuleCommand:vp:sync_running_pathway:original"), bridgeHost.calls[0]);
			Assert::IsTrue(Vpv::RunningPathway::Original(),
				L"SEAM-28: sync_running_pathway:original must flip renderer RunningPathway to Original immediately");
			Assert::AreEqual(1, s_notifyCalls);
			Assert::IsTrue(s_lastNotifiedHost == &bridgeHost && s_lastNotifiedOriginal);

			Assert::IsTrue(VpvCalls::SyncRunningPathway(&attachedRenderer, false));
			Assert::AreEqual(size_t(2), bridgeHost.calls.size());
			Assert::AreEqual(std::string("InvokeModuleCommand:vp:sync_running_pathway:vpv"), bridgeHost.calls[1]);
			Assert::IsFalse(Vpv::RunningPathway::Original(),
				L"SEAM-28: sync_running_pathway:vpv must flip renderer RunningPathway back to VP-V immediately");
			Assert::AreEqual(2, s_notifyCalls);
			Assert::IsTrue(s_lastNotifiedHost == &bridgeHost && !s_lastNotifiedOriginal);

			// 4. Verify VpvKeyOverrides.cpp and StatusMethods.inl wire SyncRunningPathway / HandleSyncModuleCommand
			//    (AUDIT-3-8-A §5 granted: VpvGuiHost damaged-file route stays on VP-V and no longer switches pathway).
			const std::string repoRoot = SettingsTestSupport::RepoRoot();
			const std::string keyOverrides = P2AuditStripCr(
				SettingsTestSupport::ReadFile(repoRoot + "src/VP-V/gui/VpvKeyOverrides.cpp"));
			const std::string applyFn = P2AuditSliceBetween(
				keyOverrides,
				"void ApplyNewLldvHeuristicChoice(",
				"void EnableDolbyVisionTunnelHandoff(");
			Assert::IsFalse(applyFn.empty());
			Assert::IsTrue(applyFn.find("SyncRunningPathway(") != std::string::npos,
				L"SEAM-28: ApplyNewLldvHeuristicChoice must forward live pathway changes via VpvCalls::SyncRunningPathway");

			const std::string statusMethodsSrc = P2AuditStripCr(
				SettingsTestSupport::ReadFile(repoRoot + "src/VP-V/modules/control/diagnostics/StatusMethods.inl"));
			Assert::IsTrue(statusMethodsSrc.find("Vpv::RunningPathway::HandleSyncModuleCommand(") != std::string::npos,
				L"SEAM-28: StatusMethods.inl InvokeModuleCommand must delegate to Vpv::RunningPathway::HandleSyncModuleCommand");

			// 5. Granted reload check (AUDIT-3-8-A §5): pathway change read from reloaded vpv.cfg reaches the renderer.
			{
				const bool prevOriginal = Vpv::RunningPathway::Original();
				struct RestorePathwayGuard { bool prev; ~RestorePathwayGuard() { Vpv::RunningPathway::Store(prev); } } restoreGuard{ prevOriginal };

				SettingsTestSupport::ScopedSplitConfigDir reloadDir(
					"vp-seam28-reload",
					"[general]\nrenderer: VP Renderer\n",
					"[vpv]\npipeline_original_pathway: on\n");
				ConfigFile host1, eff1;
				Assert::IsTrue(host1.Load(reloadDir.hostPath, ConfigFile::ReadPolicy::Fresh));
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(host1, eff1));
				std::string pathwayVal1;
				const bool orig1 = eff1.TryGetString("vpv", "pipeline_original_pathway", pathwayVal1) && pathwayVal1 == "on";
				Vpv::RunningPathway::Store(orig1);
				Assert::IsTrue(VpvCalls::SyncRunningPathway(&attachedRenderer, Vpv::RunningPathway::Original()));
				Assert::IsTrue(Vpv::RunningPathway::Original(),
					L"SEAM-28 reload: pathway=on in vpv.cfg reaches renderer as Original");
				Assert::IsTrue(s_lastNotifiedHost == &bridgeHost && s_lastNotifiedOriginal);

				SettingsTestSupport::WriteExplicitSplitConfigFiles(
					reloadDir.hostPath,
					"[general]\nrenderer: VP Renderer\n",
					"[vpv]\npipeline_original_pathway: off\n");
				ConfigFile host2, eff2;
				Assert::IsTrue(host2.Load(reloadDir.hostPath, ConfigFile::ReadPolicy::Fresh));
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(host2, eff2));
				std::string pathwayVal2;
				const bool orig2 = eff2.TryGetString("vpv", "pipeline_original_pathway", pathwayVal2) && pathwayVal2 == "on";
				Vpv::RunningPathway::Store(orig2);
				Assert::IsTrue(VpvCalls::SyncRunningPathway(&attachedRenderer, Vpv::RunningPathway::Original()));
				Assert::IsFalse(Vpv::RunningPathway::Original(),
					L"SEAM-28 reload: pathway=off in reloaded vpv.cfg reaches renderer as VP-V");
				Assert::IsTrue(s_lastNotifiedHost == &bridgeHost && !s_lastNotifiedOriginal);
			}
		}

		// SEAM-29: (1) Non-DV full-range P010 / UYVY / R210 via VpvAnalysisFrameInput::sourceSampleRangeOverride = FULL
		// with vpLimitedDomain = true maps full-range 0 -> 64 and peak -> 940 (with limited-range negative control);
		// (2) True 16-bit Vpv::FileEncoding::kP016 preserves lower 6 Q6 sub-code bits (0x4025 -> +37) in LumaRowReader::RowQ6
		// and VpFrameAnalysis::Reduce while 10-bit P010 masks 0x4025 to 0x4000 (0xFFC0u).
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam29_FullRangeNonDvOverrideAndTrue16BitP016SubCodeQ6Fidelity)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam29_FullRangeNonDvOverrideAndTrue16BitP016SubCodeQ6Fidelity)
		{
			constexpr int kW = 8;
			constexpr int kH = 4;

			// ---- Part 1A: Non-DV full-range P010 vs limited-range P010 negative control ----
			{
				const size_t rowBytes = static_cast<size_t>(kW) * 2u;
				auto p010Buf = std::make_shared<std::vector<uint8_t>>(
					rowBytes * static_cast<size_t>(kH) + rowBytes * static_cast<size_t>(kH / 2), 0u);
				// Pixel (0,0) = 10-bit code 0 (0x0000); Pixel (1,0) = 10-bit code 64 (0x1000);
				// Pixel (2,0) = 10-bit code 940 (940 << 6); Pixel (3,0) = 10-bit code 1023 (1023 << 6).
				const uint16_t testCodes10[4] = { 0u, 64u, 940u, 1023u };
				for (int y = 0; y < kH; ++y)
				{
					for (int x = 0; x < kW; ++x)
					{
						const uint16_t c10 = testCodes10[x & 3];
						P2AuditWriteLe16(
							p010Buf->data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 2u,
							static_cast<uint16_t>(c10 << 6));
					}
				}
				// Neutral UV = 512 << 6:
				uint8_t* uvBase = p010Buf->data() + rowBytes * static_cast<size_t>(kH);
				for (size_t i = 0; i < static_cast<size_t>(kW) * static_cast<size_t>(kH / 2); ++i)
					P2AuditWriteLe16(uvBase + i * 2u, static_cast<uint16_t>(512u << 6));

				VpvAnalysisFrameInput limIn{};
				limIn.encoding = VideoFrameEncoding::P010;
				limIn.nativeData = p010Buf->data();
				limIn.nativeBytes = p010Buf->size();
				limIn.nativeRowBytes = rowBytes;
				limIn.nativeOwner = p010Buf;
				limIn.width = kW;
				limIn.height = kH;
				limIn.colorspace = ColorSpace::REC_709;
				limIn.vpLimitedDomain = true;

				// Negative control: default (LIMITED) P010 keeps studio code 64 -> 64 and 0 -> 0.
				const VpvPreparedAnalysisFrame prepLim = VpvPrepareAnalysisFrame(limIn);
				Assert::IsTrue(prepLim.IsValid());
				Assert::IsTrue(prepLim.sampleRange == VideoFrameSampleRange::LIMITED);
				Assert::IsFalse(prepLim.source.fullRangeYuv, L"negative control: limited-range P010 must keep fullRangeYuv == false");
				uint16_t yLim0 = 999u, yLim64 = 999u, yLim940 = 0u;
				Assert::IsTrue(prepLim.source.SampleLuma(0, 0, yLim0));
				Assert::IsTrue(prepLim.source.SampleLuma(1, 0, yLim64));
				Assert::IsTrue(prepLim.source.SampleLuma(2, 0, yLim940));
				Assert::AreEqual(uint16_t(0), yLim0);
				Assert::AreEqual(uint16_t(64), yLim64, L"negative control: limited-range P010 preserves code 64 -> 64");
				Assert::AreEqual(uint16_t(940), yLim940);

				// Full-range override on P010: code 0 -> 64, code 1023 -> 940!
				VpvAnalysisFrameInput fullIn = limIn;
				fullIn.sourceSampleRangeOverride = VideoFrameSampleRange::FULL;
				const VpvPreparedAnalysisFrame prepFull = VpvPrepareAnalysisFrame(fullIn);
				Assert::IsTrue(prepFull.IsValid());
				Assert::IsTrue(prepFull.sampleRange == VideoFrameSampleRange::FULL,
					L"SEAM-29: sourceSampleRangeOverride=FULL must set prepared.sampleRange == FULL");
				Assert::IsTrue(prepFull.source.range == AnalysisLumaRange::Full);
				Assert::IsTrue(prepFull.source.fullRangeYuv,
					L"SEAM-29: full-range P010 with vpLimitedDomain=true must set source.fullRangeYuv == true");
				Assert::AreNotEqual(prepLim.domainKey, prepFull.domainKey,
					L"domainKey must distinguish FULL override from LIMITED P010");

				uint16_t yFull0 = 0u, yFull1023 = 0u;
				Assert::IsTrue(prepFull.source.SampleLuma(0, 0, yFull0));
				Assert::IsTrue(prepFull.source.SampleLuma(3, 0, yFull1023));
				Assert::AreEqual(uint16_t(64), yFull0, L"SEAM-29: full-range P010 code 0 must map to studio black 64");
				Assert::AreEqual(uint16_t(940), yFull1023, L"SEAM-29: full-range P010 code 1023 must map to studio white 940");
			}

			// ---- Part 1B: Non-DV full-range UYVY (8-bit 4:2:2) & R210 (10-bit packed RGB) ----
			{
				const size_t uyvyRowBytes = static_cast<size_t>(kW) * 2u;
				auto uyvyBuf = std::make_shared<std::vector<uint8_t>>(uyvyRowBytes * static_cast<size_t>(kH), 128u);
				// UYVY macro-pixel: [U0, Y0, V0, Y1]; set Y0 = 0 (full-range black), Y1 = 255 (full-range white).
				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = uyvyBuf->data() + static_cast<size_t>(y) * uyvyRowBytes;
					for (int x = 0; x < kW; x += 2)
					{
						row[x * 2 + 0] = 128u;
						row[x * 2 + 1] = 0u;
						row[x * 2 + 2] = 128u;
						row[x * 2 + 3] = 255u;
					}
				}
				VpvAnalysisFrameInput uyvyFull{};
				uyvyFull.encoding = VideoFrameEncoding::UYVY;
				uyvyFull.nativeData = uyvyBuf->data();
				uyvyFull.nativeBytes = uyvyBuf->size();
				uyvyFull.nativeRowBytes = uyvyRowBytes;
				uyvyFull.nativeOwner = uyvyBuf;
				uyvyFull.width = kW;
				uyvyFull.height = kH;
				uyvyFull.colorspace = ColorSpace::REC_709;
				uyvyFull.vpLimitedDomain = true;
				uyvyFull.sourceSampleRangeOverride = VideoFrameSampleRange::FULL;

				const VpvPreparedAnalysisFrame prepUyvy = VpvPrepareAnalysisFrame(uyvyFull);
				Assert::IsTrue(prepUyvy.IsValid());
				Assert::IsTrue(prepUyvy.sampleRange == VideoFrameSampleRange::FULL);
				Assert::IsTrue(prepUyvy.source.fullRangeYuv);
				uint16_t uy0 = 0u, uy255 = 0u;
				Assert::IsTrue(prepUyvy.source.SampleLuma(0, 0, uy0));
				Assert::IsTrue(prepUyvy.source.SampleLuma(1, 0, uy255));
				Assert::AreEqual(uint16_t(64), uy0, L"full-range UYVY Y=0 must map to studio 64");
				// UYVY decodes 8-bit Y=255 as 255 << 2 = 1020; FullLumaToLimited(1020, 1) == 937 (vs unmapped 1020):
				Assert::AreEqual(Vpv::AnalysisDomain::FullLumaToLimited(1020, 1), uy255,
					L"full-range UYVY Y=255 (code 1020) must remap via FullLumaToLimited(1020, 1) == 937");

				// R210 full-range override: R=G=B=0 -> 64, R=G=B=1023 -> 940 under vpLimitedDomain = true.
				const size_t r210RowBytes = 256u; // R210 requires 256-byte row alignment
				auto r210Buf = std::make_shared<std::vector<uint8_t>>(r210RowBytes * static_cast<size_t>(kH), 0u);
				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = r210Buf->data() + static_cast<size_t>(y) * r210RowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const uint32_t c = (x & 1) ? 1023u : 0u;
						const uint32_t w32 = (c << 20) | (c << 10) | c;
						row[x * 4 + 0] = static_cast<uint8_t>((w32 >> 24) & 0xFFu);
						row[x * 4 + 1] = static_cast<uint8_t>((w32 >> 16) & 0xFFu);
						row[x * 4 + 2] = static_cast<uint8_t>((w32 >> 8) & 0xFFu);
						row[x * 4 + 3] = static_cast<uint8_t>(w32 & 0xFFu);
					}
				}
				VpvAnalysisFrameInput r210Full{};
				r210Full.encoding = VideoFrameEncoding::R210;
				r210Full.nativeData = r210Buf->data();
				r210Full.nativeBytes = r210Buf->size();
				r210Full.nativeRowBytes = r210RowBytes;
				r210Full.nativeOwner = r210Buf;
				r210Full.width = kW;
				r210Full.height = kH;
				r210Full.colorspace = ColorSpace::REC_709;
				r210Full.vpLimitedDomain = true;
				r210Full.sourceSampleRangeOverride = VideoFrameSampleRange::FULL;

				const VpvPreparedAnalysisFrame prepR210 = VpvPrepareAnalysisFrame(r210Full);
				Assert::IsTrue(prepR210.IsValid());
				Assert::IsTrue(prepR210.sampleRange == VideoFrameSampleRange::FULL);
				uint16_t rgb0 = 0u, rgb1023 = 0u;
				Assert::IsTrue(prepR210.source.SampleLuma(0, 0, rgb0));
				Assert::IsTrue(prepR210.source.SampleLuma(1, 0, rgb1023));
				Assert::AreEqual(uint16_t(64), rgb0, L"full-range R210 (0,0,0) with vpLimitedDomain must map to 64");
				Assert::AreEqual(uint16_t(940), rgb1023, L"full-range R210 (1023,1023,1023) with vpLimitedDomain must map to 940");
			}

			// ---- Part 2: True 16-bit kP016 preserves lower 6 Q6 bits (0x4025) vs P010 masking to 0x4000 ----
			{
				constexpr uint16_t kRawWord = 0x4025u; // 256 * 64 + 37 = 16421 (10-bit studio code 256 + 37/64 Q6 fraction)
				constexpr uint16_t kMaskedP010 = 0x4000u; // 16384 (lower 6 padding bits masked by 0xFFC0u)
				const size_t rowBytes = static_cast<size_t>(kW) * 2u;
				auto planeBuf = std::make_shared<std::vector<uint8_t>>(
					rowBytes * static_cast<size_t>(kH) + rowBytes * static_cast<size_t>(kH / 2), 0u);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						P2AuditWriteLe16(
							planeBuf->data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 2u,
							kRawWord);
				uint8_t* uvBase = planeBuf->data() + rowBytes * static_cast<size_t>(kH);
				for (size_t i = 0; i < static_cast<size_t>(kW) * static_cast<size_t>(kH / 2); ++i)
					P2AuditWriteLe16(uvBase + i * 2u, 0x8000u);

				VpvAnalysisFrameInput p016In{};
				p016In.encoding = Vpv::FileEncoding::kP016;
				p016In.nativeData = planeBuf->data();
				p016In.nativeBytes = planeBuf->size();
				p016In.nativeRowBytes = rowBytes;
				p016In.nativeOwner = planeBuf;
				p016In.width = kW;
				p016In.height = kH;
				p016In.colorspace = ColorSpace::REC_709;
				p016In.vpLimitedDomain = true;

				const VpvPreparedAnalysisFrame prepP016 = VpvPrepareAnalysisFrame(p016In);
				Assert::IsTrue(prepP016.IsValid());
				Assert::AreEqual(uint8_t(16), prepP016.colorDepth, L"kP016 contract must carry colorDepth == 16");
				Assert::AreEqual(uint8_t(0), prepP016.bitShift, L"kP016 contract must carry bitShift == 0");

				VpFrameAnalysis::LumaRowReader p016Reader(prepP016.source);
				const uint16_t* rowP016 = p016Reader.RowQ6(0, 0, kW);
				Assert::IsNotNull(rowP016);
				for (int x = 0; x < kW; ++x)
					Assert::AreEqual(kRawWord, rowP016[x],
						L"SEAM-29: kP016 LumaRowReader::RowQ6 must preserve lower 6 Q6 bits (+37 in 0x4025)");

				VpFrameAnalysis::Measured measP016{};
				Assert::IsTrue(VpFrameAnalysis::Reduce(prepP016.source, FrameAnalysis::Rect{ 0, 0, kW, kH }, measP016));
				Assert::AreEqual(static_cast<uint32_t>(kRawWord), measP016.luma.minQ6);
				Assert::AreEqual(static_cast<uint32_t>(kRawWord), measP016.luma.maxQ6);
				Assert::AreEqual(static_cast<double>(kRawWord), measP016.luma.meanQ6, 1e-9,
					L"VpFrameAnalysis::Reduce on kP016 must preserve exact sub-code Q6 mean 16421.0");

				// Negative control: VideoFrameEncoding::P010 on the EXACT same bytes masks 0x4025 & 0xFFC0u -> 0x4000.
				VpvAnalysisFrameInput p010In = p016In;
				p010In.encoding = VideoFrameEncoding::P010;
				const VpvPreparedAnalysisFrame prepP010 = VpvPrepareAnalysisFrame(p010In);
				Assert::IsTrue(prepP010.IsValid());
				Assert::AreEqual(uint8_t(10), prepP010.colorDepth);
				Assert::AreEqual(uint8_t(6), prepP010.bitShift);

				VpFrameAnalysis::LumaRowReader p010Reader(prepP010.source);
				const uint16_t* rowP010 = p010Reader.RowQ6(0, 0, kW);
				Assert::IsNotNull(rowP010);
				for (int x = 0; x < kW; ++x)
					Assert::AreEqual(kMaskedP010, rowP010[x],
						L"negative control: 10-bit P010 container must mask 6 padding LSBs (0x4025 -> 0x4000)");
			}

			// ---- Part 3: Full-range kP016 smooth 16-bit Q6 remap (both VP-V limitedDomain and Original CodesFullRange) ----
			{
				// Code 1 (0x0040..0x007F): FullLumaToLimited(1, 1) == 65 and FullLumaToLimited(2, 1) == 66,
				// whereas at code 4 (FullLumaToLimited(4,1) == 67, FullLumaToLimited(5,1) == 68) and code 7:
				// FullLumaToLimited(6, 1) == 69 AND FullLumaToLimited(7, 1) == 70, FullLumaToLimited(8, 1) == 71,
				// FullLumaToLimited(3, 1) == 67 AND FullLumaToLimited(4, 1) == 67 (10-bit BuildQ6Map has a flat zero-slope plateau across 0x00C0..0x00FF!).
				Assert::AreEqual(Vpv::AnalysisDomain::FullLumaToLimited(3, 1), Vpv::AnalysisDomain::FullLumaToLimited(4, 1),
					L"precondition: 10-bit FullLumaToLimited has integer rounding plateau between codes 3 and 4");
				const uint16_t plateauWords[4] = { 0x00C0u, 0x00D4u, 0x00E8u, 0x00FCu }; // 4 sub-codes inside 10-bit code 3!
				const size_t rowBytes = static_cast<size_t>(kW) * 2u;
				auto fullP016Buf = std::make_shared<std::vector<uint8_t>>(
					rowBytes * static_cast<size_t>(kH) + rowBytes * static_cast<size_t>(kH / 2), 0u);
				for (int y = 0; y < kH; ++y)
					for (int x = 0; x < kW; ++x)
						P2AuditWriteLe16(
							fullP016Buf->data() + static_cast<size_t>(y) * rowBytes + static_cast<size_t>(x) * 2u,
							plateauWords[x & 3]);

				for (int pass = 0; pass < 2; ++pass)
				{
					VpvAnalysisFrameInput full16In{};
					full16In.encoding = Vpv::FileEncoding::kP016;
					full16In.nativeData = fullP016Buf->data();
					full16In.nativeBytes = fullP016Buf->size();
					full16In.nativeRowBytes = rowBytes;
					full16In.nativeOwner = fullP016Buf;
					full16In.width = kW;
					full16In.height = kH;
					full16In.colorspace = ColorSpace::REC_709;
					full16In.vpLimitedDomain = (pass == 0);
					full16In.sourceSampleRangeOverride = VideoFrameSampleRange::FULL;

					const VpvPreparedAnalysisFrame prepFull16 = VpvPrepareAnalysisFrame(full16In);
					Assert::IsTrue(prepFull16.IsValid());
					VpFrameAnalysis::Measured m16{};
					Assert::IsTrue(VpFrameAnalysis::Reduce(prepFull16.source, FrameAnalysis::Rect{ 0, 0, 4, 1 }, m16));
					Assert::IsTrue(m16.luma.maxQ6 > m16.luma.minQ6 + 20u,
						L"full-range kP016 must map 16-bit Q6 sub-codes smoothly across 10-bit rounding plateaus");
				}
			}

			// ---- Part 4: LIMITED override on NativeRgb (BGRA_8BIT) & VpvResolveNonDvSampleRangeOverride host matrix ----
			{
				// LIMITED override on BGRA_8BIT: studio black R=G=B=16 -> 64, studio white R=G=B=235 -> 940 (vs default FULL 16 -> 120):
				const size_t bgraRowBytes = static_cast<size_t>(kW) * 4u;
				auto bgraBuf = std::make_shared<std::vector<uint8_t>>(bgraRowBytes * static_cast<size_t>(kH), 255u);
				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = bgraBuf->data() + static_cast<size_t>(y) * bgraRowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const uint8_t v = (x & 1) ? 235u : 16u;
						row[x * 4 + 0] = v;
						row[x * 4 + 1] = v;
						row[x * 4 + 2] = v;
						row[x * 4 + 3] = 255u;
					}
				}
				VpvAnalysisFrameInput bgraLim{};
				bgraLim.encoding = VideoFrameEncoding::BGRA_8BIT;
				bgraLim.nativeData = bgraBuf->data();
				bgraLim.nativeBytes = bgraBuf->size();
				bgraLim.nativeRowBytes = bgraRowBytes;
				bgraLim.nativeOwner = bgraBuf;
				bgraLim.width = kW;
				bgraLim.height = kH;
				bgraLim.colorspace = ColorSpace::REC_709;
				bgraLim.vpLimitedDomain = true;
				bgraLim.sourceSampleRangeOverride = VideoFrameSampleRange::LIMITED;

				const VpvPreparedAnalysisFrame prepBgraLim = VpvPrepareAnalysisFrame(bgraLim);
				Assert::IsTrue(prepBgraLim.IsValid());
				uint16_t b16 = 0u, b235 = 0u;
				Assert::IsTrue(prepBgraLim.source.SampleLuma(0, 0, b16));
				Assert::IsTrue(prepBgraLim.source.SampleLuma(1, 0, b235));
				Assert::AreEqual(uint16_t(64), b16, L"LIMITED override on BGRA_8BIT must preserve studio black 16 << 2 == 64");
				Assert::AreEqual(uint16_t(940), b235, L"LIMITED override on BGRA_8BIT must preserve studio white 235 << 2 == 940");

				// Direct host precedence tests on VpvResolveNonDvSampleRangeOverride (0=Unknown, 1=Full, 2=Limited):
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					true, "full", 1u, 1u, true, false, true, true, VideoFrameSampleRange::FULL) == VideoFrameSampleRange::UNKNOWN,
					L"Original pathway must preserve UNKNOWN (no VP-V sample-range override)");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "full", 2u, 2u, false, false, false, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::FULL,
					L"explicit source_range=full must override fileNominalRange=Limited");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "limited", 1u, 1u, false, false, false, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::LIMITED,
					L"explicit source_range=limited must override fileNominalRange=Full");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "auto", 1u, 2u, false, false, false, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::FULL,
					L"queuedNominalRange=Full (1) must take precedence over stale drawNominalRange=Limited (2)");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "auto", 0u, 1u, false, false, false, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::FULL,
					L"dequeued frame (queuedNominalRange=0) must resolve from published drawNominalRange=Full (1)");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "auto", 0u, 0u, true, false, true, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::FULL,
					L"non-DV raw capture extension with rawFullRange=true must resolve FULL");
				Assert::IsTrue(VpvResolveNonDvSampleRangeOverride(
					false, "auto", 0u, 0u, true, true, true, false, VideoFrameSampleRange::UNKNOWN) == VideoFrameSampleRange::UNKNOWN,
					L"DV-tunnel raw capture extension must return UNKNOWN in non-DV resolver");
			}
		}

		// SEAM-30: CutTracker across Shot A -> monotone fade-out -> black hold -> monotone fade-in -> dissimilar Shot B
		// emits cut == false mid-fade, fadeBoundaryCompleted == true and FadeBoundariesCompleted() == 1 on exit into Shot B
		// (negative control Shot A -> black -> same Shot A gives false / 0), plus SourceResolutionMonitor window snap.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam30_CutTrackerFadeThroughBlackToDissimilarShotCompletesBoundaryAndSnapsWindow)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam30_CutTrackerFadeThroughBlackToDissimilarShotCompletesBoundaryAndSnapsWindow)
		{
			using VpUnit::CutFadeJudge::CutTracker;
			using VpUnit::CutFadeJudge::CutVerdict;
			using VpUnit::SourceStats::Record;

			auto buildFadeSequence = [](bool dissimilarExitShot, size_t& outFadeStart, size_t& outExitStart) -> std::vector<Record>
			{
				std::vector<Record> seq;
				uint32_t noiseIdx = 1u;
				// 6 steady frames of Shot A
				for (int i = 0; i < 6; ++i)
					seq.push_back(P2AuditMakeShotAP4(1.0, noiseIdx++));
				outFadeStart = seq.size();
				// 12-frame monotone fade-out of Shot A (gain 11/12 -> 0/12)
				for (int i = 1; i <= 12; ++i)
				{
					const double g = 1.0 - static_cast<double>(i) / 12.0;
					seq.push_back(P2AuditMakeShotAP4(g, noiseIdx++));
				}
				// 4-frame black hold
				for (int i = 0; i < 4; ++i)
					seq.push_back(P2AuditMakeBlackP4(noiseIdx++));
				// 12-frame monotone fade-in into Shot B (or back into Shot A for negative control)
				for (int i = 1; i <= 12; ++i)
				{
					const double g = static_cast<double>(i) / 12.0;
					seq.push_back(dissimilarExitShot
						? P2AuditMakeShotBP4(g, noiseIdx++)
						: P2AuditMakeShotAP4(g, noiseIdx++));
				}
				outExitStart = seq.size();
				// 6 steady post-fade frames of destination shot
				for (int i = 0; i < 6; ++i)
					seq.push_back(dissimilarExitShot
						? P2AuditMakeShotBP4(1.0, noiseIdx++)
						: P2AuditMakeShotAP4(1.0, noiseIdx++));
				return seq;
			};

			// 1. Positive path: Shot A -> fade-out -> black -> fade-in -> dissimilar Shot B
			size_t fadeStartAB = 0, exitStartAB = 0;
			const std::vector<Record> recsAB = buildFadeSequence(true, fadeStartAB, exitStartAB);
			CutTracker trackerAB;
			bool sawMidFadeHardCut = false;
			uint64_t completedVerdictsAB = 0;
			std::vector<CutVerdict> verdictsAB;
			for (size_t i = 0; i < recsAB.size(); ++i)
			{
				const CutVerdict v = trackerAB.Push(static_cast<uint64_t>(i + 1u), recsAB[i]);
				if (v.known)
					verdictsAB.push_back(v);
			}
			const CutVerdict tailAB = trackerAB.Provisional();
			if (tailAB.known)
				verdictsAB.push_back(tailAB);

			for (size_t i = 0; i < verdictsAB.size(); ++i)
			{
				const CutVerdict& v = verdictsAB[i];
				// Mid-fade steps inside Shot A fade-out and black hold must not fire hard cut == true:
				if (v.seq >= static_cast<uint64_t>(fadeStartAB + 2u) && v.seq <= static_cast<uint64_t>(fadeStartAB + 16u))
				{
					if (v.cut)
						sawMidFadeHardCut = true;
				}
				if (v.fadeBoundaryCompleted)
					++completedVerdictsAB;
			}
			Assert::IsFalse(sawMidFadeHardCut, L"SEAM-30: monotone fade-out and black hold must keep verdict.cut == false");
			Assert::AreEqual(uint64_t(1), trackerAB.FadeBoundariesCompleted(),
				L"SEAM-30: Shot A -> fade-to-black -> fade-in -> dissimilar Shot B must complete exactly 1 fade boundary");
			Assert::AreEqual(uint64_t(1), completedVerdictsAB,
				L"SEAM-30: CutTracker must emit verdict.fadeBoundaryCompleted == true once upon exiting into dissimilar Shot B");

			// 2. Negative control: Shot A -> fade-out -> black -> fade-in -> SAME Shot A
			size_t fadeStartAA = 0, exitStartAA = 0;
			const std::vector<Record> recsAA = buildFadeSequence(false, fadeStartAA, exitStartAA);
			CutTracker trackerAA;
			uint64_t completedVerdictsAA = 0;
			for (size_t i = 0; i < recsAA.size(); ++i)
			{
				const CutVerdict v = trackerAA.Push(static_cast<uint64_t>(i + 1u), recsAA[i]);
				if (v.known && v.fadeBoundaryCompleted)
					++completedVerdictsAA;
			}
			const CutVerdict tailAA = trackerAA.Provisional();
			if (tailAA.known && tailAA.fadeBoundaryCompleted)
				++completedVerdictsAA;
			Assert::AreEqual(uint64_t(0), trackerAA.FadeBoundariesCompleted(),
				L"negative control: Shot A -> black -> same Shot A must report FadeBoundariesCompleted() == 0");
			Assert::AreEqual(uint64_t(0), completedVerdictsAA,
				L"negative control: Shot A -> black -> same Shot A must never set verdict.fadeBoundaryCompleted");

			// Verify fadeBoundaryCompleted fired upon completing the 12-frame fade-in into steady Shot B (seq == exitStartAB == 34),
			// NEVER prematurely on Frame 1 of the dim fade-in emergence (seq == 23 at 8.3% brightness)!
			uint64_t completedSeq = 0;
			for (size_t i = 0; i < verdictsAB.size(); ++i)
				if (verdictsAB[i].fadeBoundaryCompleted)
					completedSeq = verdictsAB[i].seq;
			Assert::AreEqual(static_cast<uint64_t>(exitStartAB), completedSeq,
				L"SEAM-30: fadeBoundaryCompleted must fire when fade-in reaches steady Shot B (seq 34), never at 8.3% emergence (seq 23)");

			// 3. End-to-end live seam test: SourceFrameTap -> SkeletonModule (P4 + U7 + FillScene provisional-to-confirmed
			// FrameAnalysis::Store rewrite) -> SceneRecordReader::AcquireSceneForOwner -> SourceResolutionMonitor::Monitor!
			{
				constexpr double kPi = 3.14159265358979323846;
				constexpr int kTile = SourceResolutionMonitor::Monitor::kTile;
				struct CoherentScene
				{
					struct Wave { double fx, fy, px, py, amp; };
					std::vector<Wave> waves;
					explicit CoherentScene(unsigned seed)
					{
						std::mt19937 rng(seed);
						std::uniform_real_distribution<double> u(0.0, 1.0);
						for (int i = 0; i < 120; ++i)
						{
							const double f = 0.004 * std::pow(0.49 / 0.004, u(rng));
							const double ang = u(rng) * kPi;
							Wave w{ f * std::cos(ang), f * std::sin(ang), u(rng) * 2.0 * kPi, u(rng) * 2.0 * kPi, 0.016 / std::sqrt(f) };
							waves.push_back(w);
						}
					}
					std::vector<double> Sample(int x0, int y0, int w, int h) const
					{
						std::vector<double> out(static_cast<size_t>(w * h), 0.45);
						std::vector<double> cx(static_cast<size_t>(w)), sx(static_cast<size_t>(w));
						std::vector<double> cy(static_cast<size_t>(h)), sy(static_cast<size_t>(h));
						for (size_t wi = 0; wi < waves.size(); ++wi)
						{
							const Wave& v = waves[wi];
							for (int x = 0; x < w; ++x) { const double a = 2.0 * kPi * v.fx * (x0 + x) + v.px; cx[x] = std::cos(a); sx[x] = std::sin(a); }
							for (int y = 0; y < h; ++y) { const double b = 2.0 * kPi * v.fy * (y0 + y) + v.py; cy[y] = std::cos(b); sy[y] = std::sin(b); }
							for (int y = 0; y < h; ++y)
							{
								double* row = out.data() + static_cast<size_t>(y * w);
								const double c = v.amp * cy[y], s = v.amp * sy[y];
								for (int x = 0; x < w; ++x) row[x] += cx[x] * c - sx[x] * s;
							}
						}
						return out;
					}
				};
				auto catmullRom = [](double x) -> double {
					x = std::fabs(x);
					return x < 1.0 ? (1.5 * x * x * x - 2.5 * x * x + 1.0)
						: (x < 2.0 ? (-0.5 * x * x * x + 2.5 * x * x - 4.0 * x + 2.0) : 0.0);
				};
				auto makeCoherentTiles = [&](unsigned seed, double ratio) -> std::vector<float>
				{
					const CoherentScene sc(seed);
					std::vector<float> out(static_cast<size_t>(8 * kTile * kTile), 0.0f);
					for (int t = 0; t < 8; ++t)
					{
						const int ox = 200 + (t % 4) * 300;
						const int oy = 150 + (t / 4) * 300;
						std::vector<double> plane(static_cast<size_t>(kTile * kTile), 0.45);
						if (ratio >= 1.0)
						{
							plane = sc.Sample(ox, oy, kTile, kTile);
						}
						else
						{
							const int margin = 4;
							const int mw = static_cast<int>(std::ceil(kTile * ratio)) + 2 * margin;
							const int mx0 = static_cast<int>(std::floor(ox * ratio)) - margin;
							const int my0 = static_cast<int>(std::floor(oy * ratio)) - margin;
							const std::vector<double> master = sc.Sample(mx0, my0, mw, mw);
							std::vector<double> tmp(static_cast<size_t>(mw * kTile), 0.0);
							for (int r = 0; r < mw; ++r)
							{
								for (int x = 0; x < kTile; ++x)
								{
									const double u = (ox + x + 0.5) * ratio - 0.5 - mx0;
									const int c = static_cast<int>(std::floor(u));
									double sum = 0.0, wsum = 0.0;
									for (int k = c - 2; k <= c + 3; ++k)
									{
										const int kk = (std::max)(0, (std::min)(mw - 1, k));
										const double w = catmullRom(u - k);
										sum += master[static_cast<size_t>(r * mw + kk)] * w;
										wsum += w;
									}
									tmp[static_cast<size_t>(r * kTile + x)] = sum / wsum;
								}
							}
							for (int x = 0; x < kTile; ++x)
							{
								for (int y = 0; y < kTile; ++y)
								{
									const double u = (oy + y + 0.5) * ratio - 0.5 - my0;
									const int c = static_cast<int>(std::floor(u));
									double sum = 0.0, wsum = 0.0;
									for (int k = c - 2; k <= c + 3; ++k)
									{
										const int kk = (std::max)(0, (std::min)(mw - 1, k));
										const double w = catmullRom(u - k);
										sum += tmp[static_cast<size_t>(kk * kTile + x)] * w;
										wsum += w;
									}
									plane[static_cast<size_t>(y * kTile + x)] = sum / wsum;
								}
							}
						}
						float* dst = out.data() + static_cast<size_t>(t * kTile * kTile);
						for (int i = 0; i < kTile * kTile; ++i)
						{
							const double clamped = (std::max)(64.0 / 1023.0, (std::min)(940.0 / 1023.0, plane[static_cast<size_t>(i)]));
							dst[i] = static_cast<float>(std::floor(clamped * 1023.0 + 0.5) / 1023.0);
						}
					}
					return out;
				};

				const std::vector<float> upTiles1 = makeCoherentTiles(101u, 0.5);
				const std::vector<float> upTiles2 = makeCoherentTiles(102u, 0.5);
				const std::vector<float> upTiles3 = makeCoherentTiles(103u, 0.5);
				const std::vector<float> natTiles = makeCoherentTiles(777u, 1.0);

				// Drive the REAL SkeletonModule + FrameAnalysis::Store + SceneRecordReader + SourceResolutionMonitor chain!
				namespace RE = RendererExtension;
				namespace Tap = VpFrameAnalysis::SourceFrameTap;
				// Declare captured stack locals BEFORE hubGuard so ~hubGuard destroys SkeletonModule first (LIFO).
				const P2AuditScopedCfgFile laneCfg("[vpv.skeleton]\nanalysis_lane=on\n");
				uint64_t fakeClockUs = 1000000ull;
				P2AuditScopedHubReset hubGuard;
				auto* skPtr = new Vpv::Skeleton::SkeletonModule(
					[&laneCfg](ConfigFile& c) { return c.Load(laneCfg.cfgPath, ConfigFile::ReadPolicy::Fresh); },
					[&fakeClockUs]() { fakeClockUs += 1000ull; return fakeClockUs; });
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(skPtr));
				Vpv::Resync::ResyncExtension resyncExt;

				struct Seam30FakeRenderer
				{
					VpResync::Shadow resync;
					VpResync::Drive resyncDrive;
					Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
				} hostSeam30;

				FrameAnalysis::Store faStore(64);
				faStore.SetEnabled(true);
				struct ScopedTapStore
				{
					const void* h = nullptr;
					Vpv::Skeleton::SkeletonModule* sk = nullptr;
					~ScopedTapStore()
					{
						if (h) Tap::SetStore(h, nullptr);
						if (sk && h)
						{
							RE::LifecycleFacts gr;
							gr.host = h;
							gr.kind = RE::Lifecycle::GpuReleased;
							sk->OnLifecycle(gr);
							RE::LifecycleFacts sd;
							sd.host = h;
							sd.kind = RE::Lifecycle::Shutdown;
							sk->OnLifecycle(sd);
						}
					}
				} tapGuard{ &hostSeam30, skPtr };
				Tap::SetStore(&hostSeam30, &faStore);

				{
					RE::LifecycleFacts sa; sa.host = &hostSeam30; sa.kind = RE::Lifecycle::SettingsApplied; sa.subject = "on";
					resyncExt.OnLifecycle(sa);
					RE::LifecycleFacts gc; gc.host = &hostSeam30; gc.kind = RE::Lifecycle::GpuCreated;
					skPtr->OnLifecycle(gc);
					skPtr->OnLifecycle(sa);
				}
				SourceResolutionMonitor::Monitor mon;
				SourceResolutionMonitor::Monitor monNoFade;
				mon.SyncSceneDemand(&hostSeam30, true);
				monNoFade.SyncSceneDemand(&hostSeam30, true);

				// Synthesize 40 real 64x48 10-bit luma frames: Shot A (horizontal gradient + checker) -> 12-frame fade-out ->
				// 4-frame black (code 64) -> 12-frame fade-in -> Shot B (orthogonal vertical bars + opposite gradient):
				constexpr uint32_t kLw = 64, kLh = 48;
				std::vector<std::vector<uint16_t>> lumaFrames(40);
				auto fillLumaShot = [&](std::vector<uint16_t>& buf, bool shotB, double gain, bool blackHold)
				{
					buf.assign(kLw * kLh, uint16_t(64));
					if (blackHold)
						return;
					for (uint32_t y = 0; y < kLh; ++y)
					{
						for (uint32_t x = 0; x < kLw; ++x)
						{
							double pat = 0.0;
							if (!shotB)
								pat = (x < kLw / 2 ? 0.15 : 0.82) + 0.12 * (static_cast<double>(y) / static_cast<double>(kLh));
							else
								pat = (y < kLh / 2 ? 0.85 : 0.12) + 0.10 * (static_cast<double>(kLw - 1 - x) / static_cast<double>(kLw));
							const int code = 64 + static_cast<int>(std::llround(gain * pat * 820.0));
							buf[y * kLw + x] = static_cast<uint16_t>((std::max)(64, (std::min)(940, code)));
						}
					}
				};
				for (int i = 0; i < 40; ++i)
				{
					if (i < 6) fillLumaShot(lumaFrames[i], false, 1.0, false);
					else if (i < 18) fillLumaShot(lumaFrames[i], false, 1.0 - static_cast<double>(i - 5) / 12.0, false);
					else if (i < 22) fillLumaShot(lumaFrames[i], false, 0.0, true);
					else if (i < 34) fillLumaShot(lumaFrames[i], true, static_cast<double>(i - 21) / 12.0, false);
					else fillLumaShot(lumaFrames[i], true, 1.0, false);
				}

				// Deliver all 40 frames into SkeletonModule; exercise provisional seal at seq 35 followed by ahead skip to seq 37
				// so the provisional-to-confirmed `done` rewrite in SkeletonModule::FillScene MUST copy old.fadeBoundaryCompleted!
				auto deliverFrame = [&](uint64_t fseq)
				{
					if (fseq < 1u || fseq > 40u)
						return;
					RE::IngressContext ic{};
					ic.host = &hostSeam30; ic.seq = static_cast<int64_t>(fseq); ic.queueGeneration = 1;
					ic.stateKey = 0x1000; ic.formatKey = 7; ic.frameCounter = static_cast<int64_t>(fseq);
					ic.timestamp = static_cast<int64_t>(fseq * 1000); ic.ticksPerSecond = 24000; ic.measuredRateHz = 24.0;
					resyncExt.OnIngress(ic);
					FrameAnalysis::Identity id{};
					id.seq = fseq;
					(void)faStore.Begin(id, FrameAnalysis::kScene);
					VpSkeleton::SourceFrameView view{};
					view.seq = fseq;
					view.luma = lumaFrames[fseq - 1].data();
					view.width = kLw; view.height = kLh; view.strideSamples = kLw; view.msbShift = 6;
					Assert::IsTrue(Tap::Deliver(&hostSeam30, view));
				};
				deliverFrame(1u);
				for (uint64_t seq = 1; seq <= 36; ++seq)
				{
					deliverFrame(seq + 1u);
					fakeClockUs += 40000ull;
					RE::FrameContext bc{}; bc.host = &hostSeam30; bc.phase = RE::FramePhase::Begin; bc.seq = static_cast<int64_t>(seq);
					resyncExt.OnFrame(bc);
					(void)skPtr->OnFrame(bc);
					if (seq <= 35u)
						(void)skPtr->SceneOf(&hostSeam30, seq);
					else
					{
						deliverFrame(38u);
						// Ahead query at seq = 37 (skipping 36!) confirms seq = 35 via `done` rewrite into FrameAnalysis::Store!
						(void)skPtr->SceneOf(&hostSeam30, 37u);
					}
					RE::FrameContext ac{}; ac.host = &hostSeam30; ac.phase = RE::FramePhase::AfterRender; ac.seq = static_cast<int64_t>(seq);
					(void)skPtr->OnFrame(ac);
				}

				uint64_t storeFadeSeq = 0;
				uint32_t storeFadeCount = 0;
				for (uint64_t seq = 1; seq <= 37; ++seq)
				{
					VpSkeleton::SceneRecordReader::SceneVerdict sv{};
					const char* why = "";
					if (VpSkeleton::SceneRecordReader::AcquireSceneForOwner(&hostSeam30, seq, sv, &why) && sv.fadeBoundaryCompleted)
					{
						storeFadeSeq = seq;
						++storeFadeCount;
					}
				}
				Assert::AreEqual(1u, storeFadeCount,
					L"SEAM-30: SkeletonModule -> FrameAnalysis::Store -> SceneRecordReader must publish fadeBoundaryCompleted once");
				Assert::IsTrue(storeFadeSeq >= 34u && storeFadeSeq <= 36u,
					L"SEAM-30: store-published fadeBoundaryCompleted must land at steady Shot B arrival (34..36)");

				// Connect SourceResolutionMonitor directly to hostSeam30 (NO SetSharedSceneReader mock lambda!):
				mon.AnalyseTilesForTest(upTiles1, 8, 0.10, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 1u);
				mon.AnalyseTilesForTest(upTiles2, 8, 0.20, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 2u);
				mon.AnalyseTilesForTest(upTiles3, 8, 0.30, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 3u);
				Assert::IsTrue(mon.Read().liveRatio < 0.60,
					L"precondition: coherent 2:1 upscaled Shot A establishes liveRatio ~ 0.50");

				// Negative control on a second Monitor with NO fadeBoundaryCompleted (analysing seq = 5 inside Shot A at t = 0.50 s):
				// 3 x 0.50 + 1 x 1.0 inside the 2.0 s median window keeps unsnapped median < 0.80!
				monNoFade.AnalyseTilesForTest(upTiles1, 8, 0.10, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 1u);
				monNoFade.AnalyseTilesForTest(upTiles2, 8, 0.20, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 2u);
				monNoFade.AnalyseTilesForTest(upTiles3, 8, 0.30, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 3u);
				monNoFade.AnalyseTilesForTest(natTiles, 8, 0.50, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 5u);
				Assert::IsTrue(monNoFade.Read().liveRatio < 0.80,
					L"negative control: without fadeBoundaryCompleted or cut, 3x0.50 + 1x1.0 inside 2.0s window keeps median < 0.80");

				// Positive check (even when throttled Monitor jumps from seq = 3 -> seq = 37 across storeFadeSeq = 35!):
				mon.AnalyseTilesForTest(natTiles, 8, 0.50, 1920, 1080, {}, {}, 8, kTile, 64.0 / 1023.0, 37u);
				const SourceResolutionMonitor::Snapshot postFadeSnap = mon.Read();
				Assert::AreEqual(1.0, postFadeSnap.liveRatio, 0.05,
					L"SEAM-30: completed fade boundary through SkeletonModule/Store/SceneRecordReader must snap Monitor liveRatio to 1.0");
					monNoFade.SyncSceneDemand(&hostSeam30, false);
					mon.SyncSceneDemand(&hostSeam30, false);
			}
		}

		// SEAM-31: ResetCameraBlend(host) across monotonic sequence invalidation (seq = 10 -> 11 -> invalidate -> 12):
		// high prior blend weight resets immediately to 0 instead of decaying by 0.20/frame (with un-reset negative control).
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam31_ResetCameraBlendClearsMonotonicSequenceInvalidationWithoutResidualDecay)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam31_ResetCameraBlendClearsMonotonicSequenceInvalidationWithoutResidualDecay)
		{
			namespace RE = RendererExtension;
			P2AuditScopedHubReset hubGuard;

			const P2AuditScopedCfgFile cfgFile(
				"[vprenderer]\n"
				"vp_pipeline_original_pathway: false\n"
				"[vpv.skeleton]\n"
				"camera_link: report\n"
				"[vpv.camera]\n"
				"camera_model: on\n"
				"camera_use_dejudder: on\n");

			Vpv::Camera::CameraExtension* camExt = new Vpv::Camera::CameraExtension(
				[&cfgFile](ConfigFile& c) { return c.Load(cfgFile.cfgPath, ConfigFile::ReadPolicy::Fresh); });
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(camExt));

			int hostResetObj = 0;
			int hostLeakyObj = 0;
			const void* const hostReset = &hostResetObj;
			const void* const hostLeaky = &hostLeakyObj;
			P2AuditScopedCameraBlend blendGuardA(hostReset);
			P2AuditScopedCameraBlend blendGuardB(hostLeaky);

			struct ScopedCamHostLifecycle
			{
				Vpv::Camera::CameraExtension* cam = nullptr;
				const void* hA = nullptr;
				const void* hB = nullptr;
				~ScopedCamHostLifecycle()
				{
					if (!cam)
						return;
					for (const void* h : { hA, hB })
					{
						RE::LifecycleFacts gr;
						gr.host = h;
						gr.kind = RE::Lifecycle::GpuReleased;
						cam->OnLifecycle(gr);
						RE::LifecycleFacts sd;
						sd.host = h;
						sd.kind = RE::Lifecycle::Shutdown;
						cam->OnLifecycle(sd);
					}
				}
			} camLife{ camExt, hostReset, hostLeaky };

			for (const void* h : { hostReset, hostLeaky })
			{
				RE::LifecycleFacts gc;
				gc.host = h;
				gc.kind = RE::Lifecycle::GpuCreated;
				camExt->OnLifecycle(gc);
				RE::LifecycleFacts sa;
				sa.host = h;
				sa.kind = RE::Lifecycle::SettingsApplied;
				sa.code = 0;
				camExt->OnLifecycle(sa);
				Assert::IsTrue(Vpv::MotionHost::CameraUseDejudderEnabled(h),
					L"precondition: CameraUseDejudderEnabled must be active for both hosts");
			}

			// Build a SkeletonMemo with a CPU owner fill for kP9CameraSmoothed:
			//   - seq 10 and seq 11: high-confidence usable Translation camera motion (confidence = 0.98 >= 0.90 -> target weight 1.0)
			//   - seq 12 (monotonic seq > 11 right after invalidation!): low-confidence / unusable record (confidence = 0.0, valid = false)
			VpSkeleton::SkeletonMemo memo;
			VpSkeleton::OwnerFill p9Fill{};
			p9Fill.fill = [](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& out) -> bool
			{
				CameraModel::CameraMotion rec{};
				rec.seq = req.seq;
				rec.pairFrom = req.seq - 1u;
				rec.pairTo = req.seq;
				rec.picture.left = 0.0;
				rec.picture.top = 0.0;
				rec.picture.right = 1920.0;
				rec.picture.bottom = 1080.0;
				if (req.seq == 10u || req.seq == 11u)
				{
					rec.valid = true;
					rec.reason = CameraModel::Reason::Ok;
					rec.confidence = 0.98f;
					rec.params.type = CameraModel::ModelType::Translation;
					rec.params.h[0] = 1.0; rec.params.h[4] = 1.0; rec.params.h[8] = 1.0;
					rec.params.h[2] = 6.0; rec.params.h[5] = -2.0;
					rec.smoothed = true;
					rec.smoothedParams = rec.params;
				}
				else
				{
					// Post-invalidation monotonic seq = 12 has confidence 0.75 >= StrictPolicy floor 0.70 (so BlendState does not hard-zero)
					// while < threshold - hysteresis (0.80), so target == 0.0 and any un-reset BlendState decays 0.40 -> 0.20 > 0!
					rec.valid = true;
					rec.reason = CameraModel::Reason::Ok;
					rec.confidence = 0.75f;
					rec.params.type = CameraModel::ModelType::Translation;
					rec.params.h[0] = 1.0; rec.params.h[4] = 1.0; rec.params.h[8] = 1.0;
					rec.params.h[2] = 12.0;
					rec.smoothed = true;
					rec.smoothedParams = rec.params;
				}
				std::vector<uint8_t> pod(512u, 0u);
				const size_t n = CameraLink::EncodeSmoothedPod(rec, 2u, pod.data(), pod.size());
				if (n == 0u)
					return false;
				pod.resize(n);
				out.bytes = std::move(pod);
				return true;
			};
			const auto regRes = memo.RegisterOwnerFill(
				VpSkeleton::kP9CameraSmoothed,
				VpSkeleton::AcquireForm::Cpu,
				VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP9CameraSmoothed),
				p9Fill);
			Assert::IsTrue(regRes == VpSkeleton::SkeletonMemo::Registration::Registered);

			auto acquireAt = [&](const void* h, uint64_t fromSeq, uint64_t toSeq, float& outWeight, bool& outHasH)
			{
				float H[9] = {};
				VpSkeleton::AcquireResult lblPin;
				pl_tex lblTex = nullptr;
				outWeight = -1.0f;
				outHasH = false;
				Vpv::MotionHost::AcquireCameraHomographyAndLabels(
					h, &memo, fromSeq, toSeq, 1920, 1080, H, outHasH, lblPin, lblTex, 1.0f, &outWeight, nullptr, nullptr);
			};

			// Step seq = 10 and seq = 11 on BOTH hosts: rateLimit = 0.20/frame ramps weight 0 -> 0.20 -> 0.40!
			float wReset10 = 0.0f, wReset11 = 0.0f, wLeaky10 = 0.0f, wLeaky11 = 0.0f;
			bool hasReset = false, hasLeaky = false;
			acquireAt(hostReset, 9u, 10u, wReset10, hasReset);
			acquireAt(hostReset, 10u, 11u, wReset11, hasReset);
			acquireAt(hostLeaky, 9u, 10u, wLeaky10, hasLeaky);
			acquireAt(hostLeaky, 10u, 11u, wLeaky11, hasLeaky);
			Assert::IsTrue(hasReset && wReset11 > 0.35f, L"precondition: seq 10->11 ramps cameraWeight to 0.40");
			Assert::AreEqual(wReset11, wLeaky11, 1e-6f);

			// Monotonic non-release invalidation before seq = 12 (MotionValidity::Cause::Gap -> pending.release == false):
			// ApplyMotionInvalidate MUST genuinely invoke clearAheadPayload (zero manual ResetCameraBlend outside callback!):
			auto runNonReleaseInvalidate = [&](const void* targetHost, bool resetInClearAheadCallback, bool& outClearAheadCalled)
			{
				outClearAheadCalled = false;
				VpResync::Shadow rs;
				rs.Configure(VpResync::Shadow::Mode::Off, 16);
				VpMotion::VectorEngine ve;
				ve.motionValidity.Invalidate(MotionValidity::Cause::Gap);
				std::unique_ptr<::Dejudder::MotionWarp> dj;
				::Dejudder::AheadSchedule ahead;
				Vpv::Dejudder::ExtrasState extras;
				uint64_t estSeq = 11u, estEpoch = 1u, liveFrom = 10u;
				bool warmPending = false;
				AdaptiveDownscale::Module ad;
				VpDebander::Module deb;
				DetailPulse::Module dp;
				TextureRestore::Module tr;
				Vpv::MotionHost::MotionInvalidateHost inv{
					false, rs, ve, dj, ahead, extras, estSeq, estEpoch, liveFrom, warmPending,
					ad, deb, dp, tr,
					[]() {},
					[]() {},
					[&]() {
						outClearAheadCalled = true;
						if (resetInClearAheadCallback)
							Vpv::MotionHost::ResetCameraBlend(targetHost);
					}
				};
				Vpv::MotionHost::ApplyMotionInvalidate(inv);
				Assert::AreEqual(uint64_t(0), estSeq, L"ApplyMotionInvalidate must act on Cause::Gap and clear estSeq");
			};
			bool clearCalledReset = false, clearCalledLeaky = false;
			runNonReleaseInvalidate(hostReset, true, clearCalledReset);
			runNonReleaseInvalidate(hostLeaky, false, clearCalledLeaky);
			Assert::IsTrue(clearCalledReset && clearCalledLeaky,
				L"ApplyMotionInvalidate must invoke clearAheadPayload on non-release monotonic invalidation");

			// Also verify LvrHostSubsystemBridges.cpp's ApplyMotionInvalidate clearAheadPayload lambda calls ResetCameraBlend(this):
			const std::string bridgesSrc = P2AuditStripCr(
				SettingsTestSupport::ReadFile(SettingsTestSupport::RepoRoot() + "src/VP-V/host/LvrHostSubsystemBridges.cpp"));
			const std::string applyInvFn = P2AuditSliceBetween(
				bridgesSrc,
				"void VpvHostAccess::ImplState::ApplyMotionInvalidate()",
				"void VpvHostAccess::ImplState::UpdateDejudderEstimate(");
			Assert::IsFalse(applyInvFn.empty());
			Assert::IsTrue(applyInvFn.find("Vpv::MotionHost::ResetCameraBlend(this);") != std::string::npos,
				L"SEAM-31: ImplState::ApplyMotionInvalidate clearAheadPayload must call Vpv::MotionHost::ResetCameraBlend(this)");

			float wReset12 = -1.0f, wLeaky12 = -1.0f;
			acquireAt(hostReset, 11u, 12u, wReset12, hasReset);
			acquireAt(hostLeaky, 11u, 12u, wLeaky12, hasLeaky);

			// Negative control: without ResetCameraBlend, monotonic seq = 12 > 11 decays 0.40 -> 0.20 > 0.0 and still emits homography!
			Assert::IsTrue(wLeaky12 > 0.15f && hasLeaky,
				L"negative control: without ResetCameraBlend, monotonic seq=12 retains decayed residual weight 0.20 > 0");

			// Positive assertion: ResetCameraBlend immediately zeroes HostCameraBlendMap so seq = 12 has 0.0 weight and no stale homography!
			Assert::AreEqual(0.0f, wReset12, 1e-6f,
				L"SEAM-31: ResetCameraBlend must zero blend weight immediately across monotonic sequence invalidation");
			Assert::IsFalse(hasReset,
				L"SEAM-31: cleared camera blend must not emit stale homography on low-confidence post-invalidation frame");
		}
	};

	// =========================================================================
	// WARP GPU Helpers (Kept Strictly Outside Cpu TEST_CLASS)
	// =========================================================================
	namespace WarpHelpers
	{
		struct P2AuditScopedPlTex
		{
			pl_gpu gpu = nullptr;
			pl_tex tex = nullptr;
			P2AuditScopedPlTex() = default;
			P2AuditScopedPlTex(pl_gpu g, pl_tex t) : gpu(g), tex(t) {}
			P2AuditScopedPlTex(const P2AuditScopedPlTex&) = delete;
			P2AuditScopedPlTex& operator=(const P2AuditScopedPlTex&) = delete;
			P2AuditScopedPlTex(P2AuditScopedPlTex&& other) noexcept : gpu(other.gpu), tex(other.tex)
			{
				other.gpu = nullptr;
				other.tex = nullptr;
			}
			P2AuditScopedPlTex& operator=(P2AuditScopedPlTex&& other) noexcept
			{
				if (this != &other)
				{
					Reset();
					gpu = other.gpu;
					tex = other.tex;
					other.gpu = nullptr;
					other.tex = nullptr;
				}
				return *this;
			}
			~P2AuditScopedPlTex()
			{
				Reset();
			}
			void Reset()
			{
				if (gpu && tex)
					pl_tex_destroy(gpu, &tex);
				tex = nullptr;
			}
			pl_tex get() const { return tex; }
		};

		struct P2AuditScopedPlDispatch
		{
			pl_dispatch dp = nullptr;
			explicit P2AuditScopedPlDispatch(pl_log log, pl_gpu gpu)
				: dp(pl_dispatch_create(log, gpu))
			{
			}
			~P2AuditScopedPlDispatch()
			{
				if (dp)
					pl_dispatch_destroy(&dp);
			}
			pl_dispatch get() const { return dp; }
		};

		struct P2AuditDejudderPlanes
		{
			pl_gpu gpu = nullptr;
			pl_tex y = nullptr;
			pl_tex uv = nullptr;
			Dejudder::Planes planes{};

			~P2AuditDejudderPlanes()
			{
				if (gpu)
				{
					pl_tex_destroy(gpu, &y);
					pl_tex_destroy(gpu, &uv);
				}
			}
		};

		inline uint16_t P2AuditPatternCode16(int x, int y, int salt)
		{
			const double fx = std::sin(0.11 * static_cast<double>(x + salt * 5)) +
				0.5 * std::cos(0.07 * static_cast<double>(y - salt * 3));
			const double norm = (std::min)(1.0, (std::max)(0.0, 0.5 + 0.28 * fx));
			return static_cast<uint16_t>(std::floor(norm * 65535.0 + 0.5));
		}

		inline void P2AuditUploadDejudderPlanes(pl_gpu gpu, int w, int h, int shiftX, int shiftY, P2AuditDejudderPlanes& out)
		{
			out.gpu = gpu;
			pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
			pl_fmt rg16 = VpvGpu::Unorm16Linear(gpu, 2);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rg16);

			std::vector<uint16_t> yImg(static_cast<size_t>(w * h));
			for (int py = 0; py < h; ++py)
				for (int px = 0; px < w; ++px)
					yImg[static_cast<size_t>(py * w + px)] = P2AuditPatternCode16(px - shiftX, py - shiftY, 1);

			const int cw = w / 2;
			const int ch = h / 2;
			std::vector<uint16_t> uvImg(static_cast<size_t>(cw * ch * 2));
			for (int py = 0; py < ch; ++py)
				for (int px = 0; px < cw; ++px)
				{
					const size_t base = static_cast<size_t>((py * cw + px) * 2);
					uvImg[base + 0] = P2AuditPatternCode16(px * 2 - shiftX, py * 2 - shiftY, 3);
					uvImg[base + 1] = P2AuditPatternCode16(px * 2 - shiftX, py * 2 - shiftY, 5);
				}

			auto createTex = [&](int tw, int th, pl_fmt fmt, const uint16_t* data) -> pl_tex
			{
				pl_tex_params tp{};
				tp.w = tw;
				tp.h = th;
				tp.format = fmt;
				tp.sampleable = true;
				tp.renderable = (fmt->caps & PL_FMT_CAP_RENDERABLE) != 0;
				tp.storable = (fmt->caps & PL_FMT_CAP_STORABLE) != 0;
				tp.host_readable = true;
				tp.initial_data = data;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				return t;
			};

			out.y = createTex(w, h, r16, yImg.data());
			out.uv = createTex(cw, ch, rg16, uvImg.data());
			out.planes = Dejudder::Planes{};
			out.planes.luma = out.y;
			out.planes.chroma = out.uv;
			out.planes.chromaShiftX = 1;
			out.planes.chromaShiftY = 1;
		}

		struct P2AuditScopedPlLogCapture
		{
			TargetLutGpuFixture* fixture = nullptr;
			std::string log;
			explicit P2AuditScopedPlLogCapture(TargetLutGpuFixture& f) : fixture(&f)
			{
				fixture->CaptureLog(&log);
			}
			~P2AuditScopedPlLogCapture()
			{
				if (fixture)
					fixture->CaptureLog(nullptr);
			}
			P2AuditScopedPlLogCapture(const P2AuditScopedPlLogCapture&) = delete;
			P2AuditScopedPlLogCapture& operator=(const P2AuditScopedPlLogCapture&) = delete;
		};
	}

	// =========================================================================
	// WARP GPU Adversarial Regression Suite (Explicit Category = "GpuWarp")
	// =========================================================================
	TEST_CLASS(P2TestAndSeamAuditFixWarpTests)
	{
	public:
		// TEST-22(b) + live WARP TEST-22(a) companion:
		// Exercise high-resolution raster where HalvesForSearch() == true (128x1536: 1536^2 = 2,359,296 >= 2*1080^2)
		// alongside low-resolution !HalvesForSearch() (256x128) contrast control under VramGovernor kUserNvofCamera shed,
		// AND verify EstimateState::LiveBwd() == nullptr even when live MotionWarp::Backward() != nullptr on GPU!
		BEGIN_TEST_METHOD_ATTRIBUTE(Test22b_HighResHalvesForSearchCameraSeedHonoursGovernorShedWithLowResControl)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test22b_HighResHalvesForSearchCameraSeedHonoursGovernorShedWithLowResControl)
		{
			using namespace WarpHelpers;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP D3D11 libplacebo device");
			P2AuditScopedPlLogCapture logCapture(fixture);
			pl_gpu gpu = fixture.Gpu();

			P2AuditScopedVramReset vramReset;
			P2AuditScopedGovernorPlan govScope;

			auto makeFlow = [](int hw, int hh) {
				auto flow = std::make_shared<MotionAhead::Flow>();
				flow->halfW = hw;
				flow->halfH = hh;
				flow->gridW = (hw + 3) / 4;
				flow->gridH = (hh + 3) / 4;
				const size_t n = static_cast<size_t>(flow->gridW) * static_cast<size_t>(flow->gridH) * 2u;
				flow->forward.assign(n, static_cast<int16_t>(32));
				flow->backward.assign(n, static_cast<int16_t>(-32));
				return flow;
			};
			auto nvofCameraHeld = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				for (size_t i = 0; i < snap.heldById.size(); ++i)
					if (snap.heldById[i].first == VpSkeleton::kUserNvofCamera)
						return snap.heldById[i].second;
				return 0u;
			};
			auto nvofCameraDemandLevel0 = []() -> uint64_t {
				const VpSkeleton::VramUsers::Snapshot snap = VpSkeleton::VramUsers::Instance().Take();
				uint64_t sum = 0u;
				for (size_t i = 0; i < snap.users.size(); ++i)
					if (snap.users[i].id == VpSkeleton::kUserNvofCamera && !snap.users[i].levels.empty())
						sum += snap.users[i].levels[0];
				return sum;
			};

			Dejudder::Settings settings{};
			settings.lowRes = true; // enables HalvesForSearch() when height^2 >= 2 * 1080^2
			settings.opticalFlow = true;
			settings.opticalFlowCandidate = true;
			settings.opticalFlowSeed = true;
			settings.estCandidates = true;
			settings.opticalFlowCostTrust = false;
			settings.opticalFlowFbCheck = true; // populates Backward() on GPU for LiveBwd() check!

			// 1. High-resolution HalvesForSearch() == true (128 x 1536 -> SearchHalvings() == 1, inner half = 32 x 384):
			{
				constexpr int kHiW = 128, kHiH = 1536;
				P2AuditDejudderPlanes aHi, bHi;
				P2AuditUploadDejudderPlanes(gpu, kHiW, kHiH, 0, 0, aHi);
				P2AuditUploadDejudderPlanes(gpu, kHiW, kHiH, 8, 4, bHi);

				// Inner search resolution after 1 halving is (kHiW/2, kHiH/2) = (64, 768), so flow half is (kHiW/4, kHiH/4) = (32, 384).
				const auto hiFlow = makeFlow(kHiW / 4, kHiH / 4);
				const auto hiCamFlow = makeFlow(kHiW / 4, kHiH / 4);

				VpMotion::VectorEngine engine;
				VpMotion::EstimateState<int> st(engine);
				st.dejudder.reset(new Dejudder::MotionWarp(fixture.Log(), gpu, settings));
				Dejudder::MotionWarp& warpHi = *st.dejudder;

				govScope.Clear();
				warpHi.SetCameraSeedWanted(true);
				warpHi.SetExternalFlow(hiFlow);
				warpHi.SetExternalCameraFlow(hiCamFlow);
				Assert::IsTrue(warpHi.Estimate(aHi.planes, bHi.planes));
				Assert::AreEqual(1, warpHi.SearchHalvings(),
					L"TEST-22(b): 128x1536 with lowRes=true must trigger HalvesForSearch() == true (SearchHalvings == 1)");

				// Live GPU companion to TEST-22(a): MotionWarp::Backward() is non-null on GPU, yet EstimateState::LiveBwd() MUST stay nullptr!
				Assert::IsNotNull(warpHi.Backward(), L"precondition: opticalFlowFbCheck=true allocates non-null Backward() texture");
				Assert::IsNotNull(st.LiveField());
				Assert::IsNull(st.LiveBwd(),
					L"TEST-22(a/b): EstimateState::LiveBwd() must return nullptr even when live GPU MotionWarp::Backward() is non-null");

				Dejudder::MotionWarp::SeedState camSeedHi{};
				Assert::IsTrue(warpHi.LastCameraSeed(camSeedHi), L"high-res HalvesForSearch camera seed must engage before shed");
				const uint64_t liveHeldHi = nvofCameraHeld();
				const uint64_t liveDemandHi = nvofCameraDemandLevel0();
				Assert::IsTrue(liveHeldHi > 0u && liveDemandHi > 0u);

				// Shed kUserNvofCamera on high-res HalvesForSearch path while externalCameraFlow stops:
				govScope.PublishShed(VpSkeleton::kUserNvofCamera);
				warpHi.SetExternalFlow(hiFlow);
				warpHi.SetExternalCameraFlow(std::shared_ptr<const MotionAhead::Flow>());
				Assert::IsTrue(warpHi.Estimate(aHi.planes, bHi.planes));
				Assert::IsFalse(warpHi.LastCameraSeed(camSeedHi));
				Assert::AreEqual(uint64_t(0), nvofCameraHeld(),
					L"high-res HalvesForSearch path must release held camera-seed VRAM when shed");
				Assert::AreEqual(liveDemandHi, nvofCameraDemandLevel0(),
					L"high-res HalvesForSearch path must preserve declared level-0 demand without thrash");

				// Clear shed -> camera seed recovers at high-res HalvesForSearch:
				govScope.Clear();
				warpHi.SetExternalFlow(hiFlow);
				warpHi.SetExternalCameraFlow(hiCamFlow);
				Assert::IsTrue(warpHi.Estimate(aHi.planes, bHi.planes));
				Assert::IsTrue(warpHi.LastCameraSeed(camSeedHi));
				Assert::AreEqual(liveHeldHi, nvofCameraHeld());
			}

			// 2. Low-resolution contrast control (!HalvesForSearch(): 256 x 128 -> SearchHalvings() == 0, flow half = 128 x 64):
			{
				constexpr int kLoW = 256, kLoH = 128;
				P2AuditDejudderPlanes aLo, bLo;
				P2AuditUploadDejudderPlanes(gpu, kLoW, kLoH, 0, 0, aLo);
				P2AuditUploadDejudderPlanes(gpu, kLoW, kLoH, 8, 4, bLo);
				const auto loFlow = makeFlow(kLoW / 2, kLoH / 2);
				const auto loCamFlow = makeFlow(kLoW / 2, kLoH / 2);

				Dejudder::MotionWarp warpLo(fixture.Log(), gpu, settings);
				warpLo.SetCameraSeedWanted(true);
				warpLo.SetExternalFlow(loFlow);
				warpLo.SetExternalCameraFlow(loCamFlow);
				Assert::IsTrue(warpLo.Estimate(aLo.planes, bLo.planes));
				Assert::AreEqual(0, warpLo.SearchHalvings(),
					L"contrast control: 256x128 must take !HalvesForSearch() (SearchHalvings == 0)");
				Dejudder::MotionWarp::SeedState camSeedLo{};
				Assert::IsTrue(warpLo.LastCameraSeed(camSeedLo));
			}
			Assert::AreEqual(uint64_t(0), nvofCameraHeld());
			Assert::AreEqual(uint64_t(0), nvofCameraDemandLevel0());
			AssertCleanLibplaceboLog(logCapture.log, "Test22b");
		}

		// TEST-22(c): >= 14-descriptor VpvGpu::PassFragmentDetailedWithParamSsboOverflow WARP GPU test:
		// 14 sampled pl_tex SRVs + 4 uniform pl_shader_vars spilled into ParamSsboPool SSBO, verifying exact
		// analytical pixel sum, negative control against zeroed/dropped uniform or texture #13, and ParamSsboPool
		// buffer reuse across >= 2 * kParamSsboInFlightFrames frames without per-pass buffer churn.
		BEGIN_TEST_METHOD_ATTRIBUTE(Test22c_PassFragmentDetailedWithParamSsboOverflowFourteenTexturesAndPoolReuse)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test22c_PassFragmentDetailedWithParamSsboOverflowFourteenTexturesAndPoolReuse)
		{
			using namespace WarpHelpers;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP D3D11 libplacebo device");
			P2AuditScopedPlLogCapture logCapture(fixture);
			pl_gpu gpu = fixture.Gpu();
			P2AuditScopedPlDispatch dispatch(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch.get());

			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(r32f, L"WARP device must provide sampleable+renderable+host_readable R32F");

			constexpr int kNumTex = 14;
			static_assert(kNumTex >= VpvGpu::kD3D11CommonShaderCbvSlotCount, "must saturate D3D11 14-slot CBV/UBO limit");

			std::vector<P2AuditScopedPlTex> srvTex;
			srvTex.reserve(kNumTex);
			float texVals[kNumTex] = {};
			for (int i = 0; i < kNumTex; ++i)
			{
				texVals[i] = static_cast<float>(i + 1) * 1.25f; // 1.25, 2.50, ..., 17.50 (sum = 105 * 1.25 = 131.25)
				pl_tex_params sp{};
				sp.w = 1;
				sp.h = 1;
				sp.format = r32f;
				sp.sampleable = true;
				sp.initial_data = &texVals[i];
				pl_tex t = pl_tex_create(gpu, &sp);
				Assert::IsNotNull(t);
				srvTex.emplace_back(gpu, t);
			}

			constexpr int kTargetW = 4, kTargetH = 4;
			pl_tex_params tp{};
			tp.w = kTargetW;
			tp.h = kTargetH;
			tp.format = r32f;
			tp.sampleable = true;
			tp.renderable = true;
			tp.host_readable = true;
			P2AuditScopedPlTex targetTex(gpu, pl_tex_create(gpu, &tp));
			Assert::IsNotNull(targetTex.get());

			VpvGpu::ParamSsboPool ssboPool;
			struct ScopedPoolDestroy
			{
				pl_gpu g = nullptr;
				VpvGpu::ParamSsboPool* p = nullptr;
				~ScopedPoolDestroy() { if (g && p) p->Destroy(g); }
			} poolGuard{ gpu, &ssboPool };

			const char* const kNames[kNumTex] = {
				"t0", "t1", "t2", "t3", "t4", "t5", "t6",
				"t7", "t8", "t9", "t10", "t11", "t12", "t13"
			};
			pl_shader_desc descs[kNumTex] = {};
			for (int i = 0; i < kNumTex; ++i)
				descs[i] = VpvGpu::Sampled(kNames[i], srvTex[static_cast<size_t>(i)].get());

			const char* const kFragBody =
				"float s = texelFetch(t0, ivec2(0), 0).r + texelFetch(t1, ivec2(0), 0).r +\n"
				"          texelFetch(t2, ivec2(0), 0).r + texelFetch(t3, ivec2(0), 0).r +\n"
				"          texelFetch(t4, ivec2(0), 0).r + texelFetch(t5, ivec2(0), 0).r +\n"
				"          texelFetch(t6, ivec2(0), 0).r + texelFetch(t7, ivec2(0), 0).r +\n"
				"          texelFetch(t8, ivec2(0), 0).r + texelFetch(t9, ivec2(0), 0).r +\n"
				"          texelFetch(t10, ivec2(0), 0).r + texelFetch(t11, ivec2(0), 0).r +\n"
				"          texelFetch(t12, ivec2(0), 0).r + texelFetch(t13, ivec2(0), 0).r;\n"
				"color = vec4(s * u_scale + u_bias - u_sub + u_tail, 0.0, 0.0, 1.0);\n";

			// Run 6 frames (>= 2 * kParamSsboInFlightFrames = 6) with distinct spilled uniforms per frame:
			double texSumAnalytical = 0.0;
			for (int i = 0; i < kNumTex; ++i)
				texSumAnalytical += static_cast<double>(texVals[i]);
			Assert::AreEqual(131.25, texSumAnalytical, 1e-9);

			for (int frame = 0; frame < 6; ++frame)
			{
				ssboPool.BeginFrame();
				float uScale = 0.5f + 0.25f * static_cast<float>(frame);
				float uBias = 3.5f + static_cast<float>(frame);
				float uSub = 1.25f;
				float uTail = 0.75f * static_cast<float>(frame + 1);

				pl_shader_var vars[4] = {
					VpvGpu::Var("u_scale", &uScale),
					VpvGpu::Var("u_bias", &uBias),
					VpvGpu::Var("u_sub", &uSub),
					VpvGpu::Var("u_tail", &uTail)
				};

				const VpvGpu::PassStatus out = VpvGpu::PassFragmentDetailedWithParamSsboOverflow(
					gpu, dispatch.get(), ssboPool, targetTex.get(),
					"p2_audit_frag_14desc_ssbo", "", kFragBody,
					descs, kNumTex, vars, 4);
				Assert::IsTrue(out == VpvGpu::PassStatus::Ok,
					L"TEST-22(c): 14-descriptor PassFragmentDetailedWithParamSsboOverflow must succeed on WARP");

				std::vector<float> pixels(static_cast<size_t>(kTargetW * kTargetH), -999.0f);
				pl_tex_transfer_params dl{};
				dl.tex = targetTex.get();
				dl.ptr = pixels.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				const float expected = static_cast<float>(
					texSumAnalytical * static_cast<double>(uScale) +
					static_cast<double>(uBias) - static_cast<double>(uSub) + static_cast<double>(uTail));

				// In-test negative controls: dropped spilled uniforms (all 0) or dropped 14th texture (t13 = 17.50) diverge sharply!
				const float wrongZeroUniforms = 0.0f;
				const float wrongDroppedT13 = static_cast<float>(
					(texSumAnalytical - static_cast<double>(texVals[13])) * static_cast<double>(uScale) +
					static_cast<double>(uBias) - static_cast<double>(uSub) + static_cast<double>(uTail));
				Assert::IsTrue(std::fabs(expected - wrongZeroUniforms) > 50.0f);
				Assert::IsTrue(std::fabs(expected - wrongDroppedT13) > 8.0f);

				for (size_t px = 0; px < pixels.size(); ++px)
					Assert::AreEqual(expected, pixels[px], 1e-4f,
						L"rendered pixel must equal exact analytical sum of all 14 SRV textures and 4 SSBO-spilled uniforms");
			}

			// Verify ParamSsboPool slot reuse without per-pass buffer churn:
			// With 1 overflow dispatch per BeginFrame() across 6 frames and kParamSsboInFlightFrames == 3,
			// at most kParamSsboInFlightFrames + 1 (in fact <= 3, and 1 when single-slot per frame!) buffers are ever allocated.
			Assert::IsTrue(!ssboPool.slots.empty() &&
				ssboPool.slots.size() <= static_cast<size_t>(VpvGpu::kParamSsboInFlightFrames),
				L"ParamSsboPool must reuse pooled SSBO buffers across frames without unbounded per-pass churn");
			AssertCleanLibplaceboLog(logCapture.log, "Test22c");

			// Real WARP GPU negative control: calling unspilled VpvGpu::Detail::PassFragmentRaw on the exact same
			// 14 sampled textures + 4 uniform vars overflows D3D11's 14-slot CBV/descriptor limit under an isolated
			// error-capturing log, proving SSBO spilling is genuinely required on D3D11 WARP.
			{
				float negScale = 1.0f;
				float negBias = 2.0f;
				float negSub = 0.5f;
				float negTail = 0.25f;
				pl_shader_var negVars[4] = {
					VpvGpu::Var("u_scale", &negScale),
					VpvGpu::Var("u_bias", &negBias),
					VpvGpu::Var("u_sub", &negSub),
					VpvGpu::Var("u_tail", &negTail)
				};
				std::string rawNegLog;
				fixture.CaptureLog(&rawNegLog);
				struct RestoreCapture
				{
					TargetLutGpuFixture* f = nullptr;
					std::string* s = nullptr;
					~RestoreCapture() { if (f) f->CaptureLog(s); }
				} restoreLog{ &fixture, &logCapture.log };
				const VpvGpu::PassStatus rawStatus = VpvGpu::Detail::PassFragmentRaw(
					dispatch.get(), targetTex.get(),
					"p2_audit_frag_14desc_unspilled_neg", "", kFragBody,
					descs, kNumTex, negVars, 4);
				Assert::IsTrue(
					rawStatus != VpvGpu::PassStatus::Ok || !WithoutLibplaceboTimingNotes(rawNegLog).empty(),
					L"TEST-22(c) GPU negative control: unspilled PassFragmentRaw on 14 textures + 4 uniforms must fail or log D3D11 CBV overflow");
			}
		}

		// TEST-23(b): GPU-resident (nullptr, earlyUploadedTex) luma & chroma unpacks with RAII ScopedPlTex guards
		// for BOTH 2-plane UV formats (P010 Planar16 + NV12 Planar8) AND packed RGB formats (R210 studio BT.709 +
		// ARGB_8BIT full-range BT.709), asserting 0-LSB analytical parity + (nullptr, nullptr) fail-closed negative control.
		BEGIN_TEST_METHOD_ATTRIBUTE(Test23b_GpuResidentNullHostPtrEarlyUploadedUnpackUvAndPackedRgbBitExact)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Test23b_GpuResidentNullHostPtrEarlyUploadedUnpackUvAndPackedRgbBitExact)
		{
			using namespace WarpHelpers;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP D3D11 libplacebo device");
			P2AuditScopedPlLogCapture logCapture(fixture);
			pl_gpu gpu = fixture.Gpu();
			P2AuditScopedPlDispatch dispatch(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch.get());

			pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
			pl_fmt rg16 = VpvGpu::Unorm16Linear(gpu, 2);
			pl_fmt rgba8Raw = VpvGpu::RawRgba8Format(gpu);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rg16);
			Assert::IsNotNull(rgba8Raw);

			// ---- 0. Negative control: (nullptr, nullptr) MUST fail closed with Cause::BadGeometry ----
			{
				SourceUnpack::Request reqNeg{};
				reqNeg.packing = SourceUnpack::Packing::Planar16;
				reqNeg.width = 16;
				reqNeg.height = 8;
				reqNeg.rowBytes = 32u;
				reqNeg.chromaSubsampleY = 2;

				pl_tex_params yp = VpvGpu::MakeStorablePlaneParams(16, 8, r16, true);
				pl_tex_params uvp = VpvGpu::MakeStorablePlaneParams(8, 4, rg16, true);
				P2AuditScopedPlTex dstYNeg(gpu, pl_tex_create(gpu, &yp));
				P2AuditScopedPlTex dstUvNeg(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsNotNull(dstYNeg.get());
				Assert::IsNotNull(dstUvNeg.get());

				SourceUnpack::Cause causeY = SourceUnpack::Cause::None;
				SourceUnpack::Cause causeUv = SourceUnpack::Cause::None;
				std::string errY, errUv;
				Assert::IsFalse(SourceUnpack::UnpackToTarget(
					gpu, dispatch.get(), reqNeg, nullptr, nullptr, dstYNeg.get(), &causeY, &errY),
					L"negative control: (nullptr, nullptr) luma unpack must fail closed");
				Assert::IsTrue(causeY == SourceUnpack::Cause::BadGeometry);
				Assert::IsFalse(SourceUnpack::UnpackChromaToTarget(
					gpu, dispatch.get(), reqNeg, nullptr, nullptr, dstUvNeg.get(), &causeUv, &errUv),
					L"negative control: (nullptr, nullptr) chroma unpack must fail closed");
				Assert::IsTrue(causeUv == SourceUnpack::Cause::BadGeometry);
			}

			// ---- 1. 2-Plane UV Format: P010 (Planar16, 4:2:0, padded rowBytes) via (nullptr, earlyUploadedTex) ----
			{
				constexpr int kW = 32, kH = 16;
				SourceUnpack::Request reqP010{};
				reqP010.packing = SourceUnpack::Packing::Planar16;
				reqP010.width = kW;
				reqP010.height = kH;
				reqP010.rowBytes = 96u; // padded beyond kW * 2 = 64 bytes (divisible by 4)
				reqP010.chromaSubsampleY = 2;
				Assert::IsTrue(SourceUnpack::Validate(reqP010) == SourceUnpack::Cause::None);
				Assert::IsTrue(SourceUnpack::ValidateChroma(reqP010) == SourceUnpack::Cause::None);

				const size_t totalRows = SourceUnpack::RequiredRawRows(reqP010, true);
				Assert::AreEqual(static_cast<size_t>(kH + kH / 2), totalRows);
				std::vector<uint8_t> rawP010(reqP010.rowBytes * totalRows, 0xCCu);
				std::vector<uint16_t> expY(static_cast<size_t>(kW * kH), 0u);
				std::vector<uint16_t> expUv(static_cast<size_t>((kW / 2) * (kH / 2) * 2), 0u);

				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = rawP010.data() + static_cast<size_t>(y) * reqP010.rowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const uint16_t code10 = static_cast<uint16_t>(64 + ((y * 37 + x * 19) % 877));
						const uint16_t word16 = static_cast<uint16_t>(code10 << 6);
						P2AuditWriteLe16(row + static_cast<size_t>(x) * 2u, word16);
						expY[static_cast<size_t>(y * kW + x)] = word16;
					}
				}
				for (int cy = 0; cy < kH / 2; ++cy)
				{
					uint8_t* uvRow = rawP010.data() + static_cast<size_t>(kH + cy) * reqP010.rowBytes;
					for (int cx = 0; cx < kW / 2; ++cx)
					{
						const uint16_t cb10 = static_cast<uint16_t>(64 + ((cy * 53 + cx * 29) % 897));
						const uint16_t cr10 = static_cast<uint16_t>(64 + ((cy * 71 + cx * 41 + 113) % 897));
						const uint16_t cb16 = static_cast<uint16_t>(cb10 << 6);
						const uint16_t cr16 = static_cast<uint16_t>(cr10 << 6);
						P2AuditWriteLe16(uvRow + static_cast<size_t>(cx) * 4u + 0u, cb16);
						P2AuditWriteLe16(uvRow + static_cast<size_t>(cx) * 4u + 2u, cr16);
						expUv[static_cast<size_t>((cy * (kW / 2) + cx) * 2 + 0)] = cb16;
						expUv[static_cast<size_t>((cy * (kW / 2) + cx) * 2 + 1)] = cr16;
					}
				}

				pl_tex_params rawTp{};
				rawTp.w = static_cast<int>(reqP010.rowBytes / 4u);
				rawTp.h = static_cast<int>(totalRows);
				rawTp.format = rgba8Raw;
				rawTp.sampleable = true;
				rawTp.initial_data = rawP010.data();
				P2AuditScopedPlTex earlyUploadedP010(gpu, pl_tex_create(gpu, &rawTp));
				Assert::IsNotNull(earlyUploadedP010.get());

				// Overwrite host vector to prove zero host-pointer dependency!
				std::fill(rawP010.begin(), rawP010.end(), uint8_t(0));

				pl_tex_params yp = VpvGpu::MakeStorablePlaneParams(kW, kH, r16, true);
				pl_tex_params uvp = VpvGpu::MakeStorablePlaneParams(kW / 2, kH / 2, rg16, true);
				P2AuditScopedPlTex dstY(gpu, pl_tex_create(gpu, &yp));
				P2AuditScopedPlTex dstUv(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsNotNull(dstY.get());
				Assert::IsNotNull(dstUv.get());

				SourceUnpack::Cause cause = SourceUnpack::Cause::None;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackToTarget(
					gpu, dispatch.get(), reqP010, nullptr, earlyUploadedP010.get(), dstY.get(), &cause, &err),
					L"TEST-23(b): P010 (nullptr, earlyUploadedTex) luma unpack must succeed");
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(
					gpu, dispatch.get(), reqP010, nullptr, earlyUploadedP010.get(), dstUv.get(), &cause, &err),
					L"TEST-23(b): P010 (nullptr, earlyUploadedTex) UV chroma unpack must succeed");

				std::vector<uint16_t> gotY(expY.size(), 0u);
				std::vector<uint16_t> gotUv(expUv.size(), 0u);
				pl_tex_transfer_params dlY{};
				dlY.tex = dstY.get();
				dlY.ptr = gotY.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlY));
				pl_tex_transfer_params dlUv{};
				dlUv.tex = dstUv.get();
				dlUv.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlUv));

				for (size_t i = 0; i < expY.size(); ++i)
					Assert::AreEqual(expY[i], gotY[i], L"P010 earlyUploaded luma bit-exact mismatch");
				for (size_t i = 0; i < expUv.size(); ++i)
					Assert::AreEqual(expUv[i], gotUv[i], L"P010 earlyUploaded UV chroma bit-exact mismatch");
			}

			// ---- 2. Packed RGB Format: R210 (10-bit studio BT.709, padded stride) via (nullptr, earlyUploadedTex) ----
			{
				constexpr int kW = 64, kH = 8;
				SourceUnpack::Request reqR210{};
				reqR210.packing = SourceUnpack::Packing::Rgb10R210;
				reqR210.width = kW;
				reqR210.height = kH;
				reqR210.rowBytes = 272u; // padded stride (divisible by 4)
				reqR210.fullRange = false;
				reqR210.matrix = SourceUnpack::ColorMatrix::Bt709;
				reqR210.containerBigEndian = true;
				reqR210.chromaSubsampleY = 1;
				Assert::IsTrue(SourceUnpack::Validate(reqR210) == SourceUnpack::Cause::None);
				Assert::IsTrue(SourceUnpack::ValidateChroma(reqR210) == SourceUnpack::Cause::None);

				auto roundQ20 = [](int64_t v) -> int {
					const int64_t half = int64_t(1) << 19;
					return v >= 0 ? static_cast<int>((v + half) >> 20) : -static_cast<int>(((-v) + half) >> 20);
				};
				auto clampInt = [](int v, int lo, int hi) -> int {
					return v < lo ? lo : (v > hi ? hi : v);
				};
				// Exact ITU-R BT.709-6 10-bit R210 studio-swing integer Q20 coefficients:
				const int lim709[9] = {
					217951, 733202, 74017,
					-120138, -404150, 524288,
					524288, -476214, -48074
				};

				std::vector<uint8_t> rawR210(reqR210.rowBytes * static_cast<size_t>(kH), 0x5Au);
				std::vector<uint16_t> expY(static_cast<size_t>(kW * kH), 0u);
				std::vector<uint16_t> expUv(static_cast<size_t>(kW * kH * 2), 0u);

				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = rawR210.data() + static_cast<size_t>(y) * reqR210.rowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const int idx = y * kW + x;
						const bool gray = (y == 0);
						const int g10 = (idx * 17) & 1023;
						const int r10 = gray ? g10 : ((idx * 97 + 13) & 1023);
						const int gr10 = gray ? g10 : ((idx * 251 + 512) & 1023);
						const int b10 = gray ? g10 : ((idx * 409 + 1023) & 1023);

						const uint32_t w32 = (static_cast<uint32_t>(r10) << 20) |
							(static_cast<uint32_t>(gr10) << 10) | static_cast<uint32_t>(b10);
						uint8_t* px = row + static_cast<size_t>(x) * 4u;
						px[0] = static_cast<uint8_t>((w32 >> 24) & 0xFFu);
						px[1] = static_cast<uint8_t>((w32 >> 16) & 0xFFu);
						px[2] = static_cast<uint8_t>((w32 >> 8) & 0xFFu);
						px[3] = static_cast<uint8_t>(w32 & 0xFFu);

						const int64_t ox = r10 - 64;
						const int64_t oy = gr10 - 64;
						const int64_t oz = b10 - 64;
						const int y10 = clampInt(64 + roundQ20(
							int64_t(lim709[0]) * ox + int64_t(lim709[1]) * oy + int64_t(lim709[2]) * oz), 0, 1023);
						const int cb10 = clampInt(512 + roundQ20(
							int64_t(lim709[3]) * ox + int64_t(lim709[4]) * oy + int64_t(lim709[5]) * oz), 0, 1023);
						const int cr10 = clampInt(512 + roundQ20(
							int64_t(lim709[6]) * ox + int64_t(lim709[7]) * oy + int64_t(lim709[8]) * oz), 0, 1023);
						expY[static_cast<size_t>(idx)] = static_cast<uint16_t>(y10 << 6);
						expUv[static_cast<size_t>(idx * 2 + 0)] = static_cast<uint16_t>(cb10 << 6);
						expUv[static_cast<size_t>(idx * 2 + 1)] = static_cast<uint16_t>(cr10 << 6);
					}
				}

				pl_tex_params rawTp{};
				rawTp.w = static_cast<int>(reqR210.rowBytes / 4u);
				rawTp.h = kH;
				rawTp.format = rgba8Raw;
				rawTp.sampleable = true;
				rawTp.initial_data = rawR210.data();
				P2AuditScopedPlTex earlyUploadedR210(gpu, pl_tex_create(gpu, &rawTp));
				Assert::IsNotNull(earlyUploadedR210.get());

				// Wipe host staging memory so any accidental host read would fail immediately:
				std::fill(rawR210.begin(), rawR210.end(), uint8_t(0));

				pl_tex_params yp = VpvGpu::MakeStorablePlaneParams(kW, kH, r16, true);
				pl_tex_params uvp = VpvGpu::MakeStorablePlaneParams(kW, kH, rg16, true);
				P2AuditScopedPlTex dstY(gpu, pl_tex_create(gpu, &yp));
				P2AuditScopedPlTex dstUv(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsNotNull(dstY.get());
				Assert::IsNotNull(dstUv.get());

				SourceUnpack::Cause cause = SourceUnpack::Cause::None;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackToTarget(
					gpu, dispatch.get(), reqR210, nullptr, earlyUploadedR210.get(), dstY.get(), &cause, &err),
					L"TEST-23(b): R210 (nullptr, earlyUploadedTex) luma unpack must succeed");
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(
					gpu, dispatch.get(), reqR210, nullptr, earlyUploadedR210.get(), dstUv.get(), &cause, &err),
					L"TEST-23(b): R210 (nullptr, earlyUploadedTex) chroma unpack must succeed");

				std::vector<uint16_t> gotY(expY.size(), 0u);
				std::vector<uint16_t> gotUv(expUv.size(), 0u);
				pl_tex_transfer_params dlY{};
				dlY.tex = dstY.get();
				dlY.ptr = gotY.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlY));
				pl_tex_transfer_params dlUv{};
				dlUv.tex = dstUv.get();
				dlUv.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlUv));

				for (size_t i = 0; i < expY.size(); ++i)
					Assert::AreEqual(expY[i], gotY[i], L"R210 earlyUploaded luma bit-exact BT.709 mismatch");
				for (size_t i = 0; i < expUv.size(); ++i)
					Assert::AreEqual(expUv[i], gotUv[i], L"R210 earlyUploaded chroma bit-exact BT.709 mismatch");
			}

			// ---- 3. 2-Plane UV Format: NV12 (Planar8, 4:2:0, padded rowBytes) via (nullptr, earlyUploadedTex) ----
			{
				constexpr int kW = 32, kH = 16;
				SourceUnpack::Request reqNv12{};
				reqNv12.packing = SourceUnpack::Packing::Planar8;
				reqNv12.width = kW;
				reqNv12.height = kH;
				reqNv12.rowBytes = 48u; // padded beyond kW = 32 bytes (divisible by 4)
				reqNv12.chromaSubsampleY = 2;
				Assert::IsTrue(SourceUnpack::Validate(reqNv12) == SourceUnpack::Cause::None);
				Assert::IsTrue(SourceUnpack::ValidateChroma(reqNv12) == SourceUnpack::Cause::None);

				const size_t totalRows = SourceUnpack::RequiredRawRows(reqNv12, true);
				Assert::AreEqual(static_cast<size_t>(kH + kH / 2), totalRows);
				std::vector<uint8_t> rawNv12(reqNv12.rowBytes * totalRows, 0xA5u);
				std::vector<uint16_t> expY(static_cast<size_t>(kW * kH), 0u);
				std::vector<uint16_t> expUv(static_cast<size_t>((kW / 2) * (kH / 2) * 2), 0u);

				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = rawNv12.data() + static_cast<size_t>(y) * reqNv12.rowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const uint8_t y8 = static_cast<uint8_t>(16 + ((y * 23 + x * 11) % 220));
						row[x] = y8;
						expY[static_cast<size_t>(y * kW + x)] = static_cast<uint16_t>(uint16_t(y8) << 8);
					}
				}
				for (int cy = 0; cy < kH / 2; ++cy)
				{
					uint8_t* uvRow = rawNv12.data() + static_cast<size_t>(kH + cy) * reqNv12.rowBytes;
					for (int cx = 0; cx < kW / 2; ++cx)
					{
						const uint8_t cb8 = static_cast<uint8_t>(16 + ((cy * 31 + cx * 17) % 225));
						const uint8_t cr8 = static_cast<uint8_t>(16 + ((cy * 43 + cx * 29 + 57) % 225));
						uvRow[cx * 2 + 0] = cb8;
						uvRow[cx * 2 + 1] = cr8;
						expUv[static_cast<size_t>((cy * (kW / 2) + cx) * 2 + 0)] = static_cast<uint16_t>(uint16_t(cb8) << 8);
						expUv[static_cast<size_t>((cy * (kW / 2) + cx) * 2 + 1)] = static_cast<uint16_t>(uint16_t(cr8) << 8);
					}
				}

				pl_tex_params rawTp{};
				rawTp.w = static_cast<int>(reqNv12.rowBytes / 4u);
				rawTp.h = static_cast<int>(totalRows);
				rawTp.format = rgba8Raw;
				rawTp.sampleable = true;
				rawTp.initial_data = rawNv12.data();
				P2AuditScopedPlTex earlyUploadedNv12(gpu, pl_tex_create(gpu, &rawTp));
				Assert::IsNotNull(earlyUploadedNv12.get());
				std::fill(rawNv12.begin(), rawNv12.end(), uint8_t(0));

				pl_tex_params yp = VpvGpu::MakeStorablePlaneParams(kW, kH, r16, true);
				pl_tex_params uvp = VpvGpu::MakeStorablePlaneParams(kW / 2, kH / 2, rg16, true);
				P2AuditScopedPlTex dstY(gpu, pl_tex_create(gpu, &yp));
				P2AuditScopedPlTex dstUv(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsNotNull(dstY.get());
				Assert::IsNotNull(dstUv.get());

				SourceUnpack::Cause cause = SourceUnpack::Cause::None;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackToTarget(
					gpu, dispatch.get(), reqNv12, nullptr, earlyUploadedNv12.get(), dstY.get(), &cause, &err),
					L"TEST-23(b): NV12 Planar8 (nullptr, earlyUploadedTex) luma unpack must succeed");
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(
					gpu, dispatch.get(), reqNv12, nullptr, earlyUploadedNv12.get(), dstUv.get(), &cause, &err),
					L"TEST-23(b): NV12 Planar8 (nullptr, earlyUploadedTex) UV chroma unpack must succeed");

				std::vector<uint16_t> gotY(expY.size(), 0u);
				std::vector<uint16_t> gotUv(expUv.size(), 0u);
				pl_tex_transfer_params dlY{}; dlY.tex = dstY.get(); dlY.ptr = gotY.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlY));
				pl_tex_transfer_params dlUv{}; dlUv.tex = dstUv.get(); dlUv.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlUv));

				for (size_t i = 0; i < expY.size(); ++i)
					Assert::AreEqual(expY[i], gotY[i], L"NV12 earlyUploaded luma bit-exact mismatch");
				for (size_t i = 0; i < expUv.size(); ++i)
					Assert::AreEqual(expUv[i], gotUv[i], L"NV12 earlyUploaded UV chroma bit-exact mismatch");
			}

			// ---- 4. Packed RGB Format: ARGB_8BIT (Rgb8, full-range BT.709, padded stride) via (nullptr, earlyUploadedTex) ----
			{
				constexpr int kW = 32, kH = 8;
				SourceUnpack::Request reqArgb{};
				reqArgb.packing = SourceUnpack::Packing::Rgb8;
				reqArgb.width = kW;
				reqArgb.height = kH;
				reqArgb.rowBytes = 144u; // padded beyond kW * 4 = 128 bytes (divisible by 4)
				reqArgb.fullRange = true;
				reqArgb.matrix = SourceUnpack::ColorMatrix::Bt709;
				reqArgb.containerBigEndian = true; // ARGB_8BIT: [A, R, G, B]
				reqArgb.chromaSubsampleY = 1;
				Assert::IsTrue(SourceUnpack::Validate(reqArgb) == SourceUnpack::Cause::None);
				Assert::IsTrue(SourceUnpack::ValidateChroma(reqArgb) == SourceUnpack::Cause::None);

				const Vpv::AnalysisDomain::FullRgbCoefficients& fc = Vpv::AnalysisDomain::BT709_FULL;
				std::vector<uint8_t> rawArgb(reqArgb.rowBytes * static_cast<size_t>(kH), 0x3Cu);
				std::vector<uint16_t> expY(static_cast<size_t>(kW * kH), 0u);
				std::vector<uint16_t> expUv(static_cast<size_t>(kW * kH * 2), 0u);

				for (int y = 0; y < kH; ++y)
				{
					uint8_t* row = rawArgb.data() + static_cast<size_t>(y) * reqArgb.rowBytes;
					for (int x = 0; x < kW; ++x)
					{
						const int idx = y * kW + x;
						const bool gray = (y == 0);
						const int g8 = (idx * 9) & 255;
						const int r8 = gray ? g8 : ((idx * 37 + 19) & 255);
						const int gr8 = gray ? g8 : ((idx * 73 + 91) & 255);
						const int b8 = gray ? g8 : ((idx * 131 + 211) & 255);
						uint8_t* px = row + static_cast<size_t>(x) * 4u;
						px[0] = 0xFFu;
						px[1] = static_cast<uint8_t>(r8);
						px[2] = static_cast<uint8_t>(gr8);
						px[3] = static_cast<uint8_t>(b8);

						const int r10 = (r8 * 1023 + 127) / 255;
						const int g10 = (gr8 * 1023 + 127) / 255;
						const int b10 = (b8 * 1023 + 127) / 255;
						const int64_t ys = int64_t(fc.yR) * r10 + int64_t(fc.yG) * g10 + int64_t(fc.yB) * b10;
						const int64_t cbs = int64_t(fc.cbR) * r10 + int64_t(fc.cbG) * g10 + int64_t(fc.cbB) * b10;
						const int64_t crs = int64_t(fc.crR) * r10 + int64_t(fc.crG) * g10 + int64_t(fc.crB) * b10;
						const uint16_t y10 = Vpv::AnalysisDomain::FullLumaToLimited(ys, 65536);
						const uint16_t cb10 = Vpv::AnalysisDomain::FullChromaToLimited(cbs, 65536);
						const uint16_t cr10 = Vpv::AnalysisDomain::FullChromaToLimited(crs, 65536);
						expY[static_cast<size_t>(idx)] = static_cast<uint16_t>(y10 << 6);
						expUv[static_cast<size_t>(idx * 2 + 0)] = static_cast<uint16_t>(cb10 << 6);
						expUv[static_cast<size_t>(idx * 2 + 1)] = static_cast<uint16_t>(cr10 << 6);
					}
				}

				pl_tex_params rawTp{};
				rawTp.w = static_cast<int>(reqArgb.rowBytes / 4u);
				rawTp.h = kH;
				rawTp.format = rgba8Raw;
				rawTp.sampleable = true;
				rawTp.initial_data = rawArgb.data();
				P2AuditScopedPlTex earlyUploadedArgb(gpu, pl_tex_create(gpu, &rawTp));
				Assert::IsNotNull(earlyUploadedArgb.get());
				std::fill(rawArgb.begin(), rawArgb.end(), uint8_t(0));

				pl_tex_params yp = VpvGpu::MakeStorablePlaneParams(kW, kH, r16, true);
				pl_tex_params uvp = VpvGpu::MakeStorablePlaneParams(kW, kH, rg16, true);
				P2AuditScopedPlTex dstY(gpu, pl_tex_create(gpu, &yp));
				P2AuditScopedPlTex dstUv(gpu, pl_tex_create(gpu, &uvp));
				Assert::IsNotNull(dstY.get());
				Assert::IsNotNull(dstUv.get());

				SourceUnpack::Cause cause = SourceUnpack::Cause::None;
				std::string err;
				Assert::IsTrue(SourceUnpack::UnpackToTarget(
					gpu, dispatch.get(), reqArgb, nullptr, earlyUploadedArgb.get(), dstY.get(), &cause, &err),
					L"TEST-23(b): ARGB_8BIT (nullptr, earlyUploadedTex) luma unpack must succeed");
				Assert::IsTrue(SourceUnpack::UnpackChromaToTarget(
					gpu, dispatch.get(), reqArgb, nullptr, earlyUploadedArgb.get(), dstUv.get(), &cause, &err),
					L"TEST-23(b): ARGB_8BIT (nullptr, earlyUploadedTex) chroma unpack must succeed");

				std::vector<uint16_t> gotY(expY.size(), 0u);
				std::vector<uint16_t> gotUv(expUv.size(), 0u);
				pl_tex_transfer_params dlY{}; dlY.tex = dstY.get(); dlY.ptr = gotY.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlY));
				pl_tex_transfer_params dlUv{}; dlUv.tex = dstUv.get(); dlUv.ptr = gotUv.data();
				Assert::IsTrue(pl_tex_download(gpu, &dlUv));

				for (size_t i = 0; i < expY.size(); ++i)
					Assert::AreEqual(expY[i], gotY[i], L"ARGB_8BIT earlyUploaded luma bit-exact BT.709 mismatch");
				for (size_t i = 0; i < expUv.size(); ++i)
					Assert::AreEqual(expUv[i], gotUv[i], L"ARGB_8BIT earlyUploaded chroma bit-exact BT.709 mismatch");
			}
			AssertCleanLibplaceboLog(logCapture.log, "Test23b");
		}

		// SEAM-27: Verify TdHostConnection syncs "scratch_arena" FallbackCatalog::Decision after a chroma ScratchArena
		// shortage in Mode::On AND releases "scratch_arena" when EnsureArenaReserved recovers in Mode::Shadow.
		BEGIN_TEST_METHOD_ATTRIBUTE(Seam27_TdHostConnectionSyncsChromaScratchArenaShortageAndReleasesOnShadowRecovery)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Seam27_TdHostConnectionSyncsChromaScratchArenaShortageAndReleasesOnShadowRecovery)
		{
			using namespace WarpHelpers;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP D3D11 libplacebo device");
			P2AuditScopedPlLogCapture logCapture(fixture);
			pl_gpu gpu = fixture.Gpu();
			P2AuditScopedPlDispatch dispatch(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch.get());

			P2AuditScopedVramReset vramReset;
			P2AuditScopedGovernorPlan govReset;

			pl_fmt r16 = VpvGpu::Unorm16Linear(gpu, 1);
			pl_fmt rg16 = VpvGpu::Unorm16Linear(gpu, 2);
			Assert::IsNotNull(r16);
			Assert::IsNotNull(rg16);

			constexpr int kW = 64, kH = 64;
			std::vector<uint16_t> yInit(static_cast<size_t>(kW * kH), static_cast<uint16_t>(300u << 6));
			std::vector<uint16_t> uvGoodInit(static_cast<size_t>((kW / 2) * (kH / 2) * 2), static_cast<uint16_t>(512u << 6));

			auto createSampledTex = [&](int tw, int th, pl_fmt fmt, const uint16_t* init) -> P2AuditScopedPlTex
			{
				pl_tex_params tp{};
				tp.w = tw;
				tp.h = th;
				tp.format = fmt;
				tp.sampleable = true;
				tp.storable = (fmt->caps & PL_FMT_CAP_STORABLE) != 0;
				tp.initial_data = init;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				return P2AuditScopedPlTex(gpu, t);
			};

			P2AuditScopedPlTex yTex = createSampledTex(kW, kH, r16, yInit.data());
			P2AuditScopedPlTex uvGoodTex = createSampledTex(kW / 2, kH / 2, rg16, uvGoodInit.data());

			auto makeYcbcrFrame = [](pl_tex y, pl_tex uv, int cropW, int cropH) -> pl_frame
			{
				pl_frame fr{};
				fr.num_planes = 2;
				fr.planes[0].texture = y;
				fr.planes[0].components = 1;
				fr.planes[0].component_mapping[0] = 0;
				fr.planes[1].texture = uv;
				fr.planes[1].components = 2;
				fr.planes[1].component_mapping[0] = 1;
				fr.planes[1].component_mapping[1] = 2;
				fr.repr.sys = PL_COLOR_SYSTEM_BT_709;
				fr.repr.levels = PL_COLOR_LEVELS_LIMITED;
				fr.repr.bits.sample_depth = 16;
				fr.repr.bits.color_depth = 10;
				fr.repr.bits.bit_shift = 6;
				fr.crop.x0 = 0.0f;
				fr.crop.y0 = 0.0f;
				fr.crop.x1 = static_cast<float>(cropW);
				fr.crop.y1 = static_cast<float>(cropH);
				return fr;
			};

			int fakeHostKey = 0;
			TdHostTestSupport::RecordingDemand demand;
			TdHostTestSupport::RecordingProducts products;
			for (uint64_t s = 1; s <= 6; ++s)
			{
				products.p15[s] = TdHostTestSupport::P15Record(s, QualityPattern::FrameRole::Peak, true);
				products.p16[s] = TdHostTestSupport::P16Entry(s, 2.0, 8.0, 0x2000u + static_cast<uint32_t>(s));
			}

			// ---- Part 1: Chroma ScratchArena shortage in Mode::On syncs Engaged("scratch_arena") ----
			{
				TdV2::TdHostConnection connOn;
				struct ScopedConnRelease
				{
					TdV2::TdHostConnection* c = nullptr;
					pl_gpu g = nullptr;
					~ScopedConnRelease() { if (c) c->Release(g); }
				} connOnGuard{ &connOn, gpu };

				VpvRenderer::Fields onFields;
				onFields.temporalDetail = "on";

				std::map<std::string, FallbackCatalog::Decision> synced;
				auto recordFb = [&](const FallbackCatalog::Decision& d)
				{
					if (!d.id.empty())
						synced[d.id] = d;
				};

				// Negative control first: standard 64x64 Y + 32x32 UV 4:2:0 across 2 frames runs both luma & chroma cleanly
				// with "scratch_arena" NOT engaged!
				const pl_frame goodImg = makeYcbcrFrame(yTex.get(), uvGoodTex.get(), kW, kH);
				for (uint64_t seq = 1; seq <= 2; ++seq)
				{
					TdV2::TdHostConnection::Frame tf{};
					tf.settings = &onFields;
					tf.host = &fakeHostKey;
					tf.seq = seq;
					tf.width = kW;
					tf.height = kH;
					tf.demand = &demand;
					tf.products = &products;
					tf.syncFallback = recordFb;
					connOn.OnFrame(tf);
					connOn.ArmRenderContext(gpu, dispatch.get(), goodImg, nullptr, 24.0, false, recordFb);
					pl_frame outFr{};
					Assert::IsTrue(connOn.ApplyEntrancePicturePass(
						gpu, dispatch.get(), goodImg, outFr, seq, 1.0, 1.0, 0, false, false, recordFb));
				}
				Assert::IsFalse(synced["scratch_arena"].engaged,
					L"negative control: well-matched 64x64 / 32x32 4:2:0 frame must keep scratch_arena released");

				// Now trigger a real chroma-only ScratchArena shortage (valid 64x64 Y + 32x32 UV 4:2:0 across 2 frames
				// with chroma arena reservation omitted via test fault injection so luma succeeds and ProcessChromaGpu
				// fails ScratchArena::Acquire("td_v2_chroma", ...) -> StandInKind::GpuScratchShortage):
				connOn.Release(gpu);
				synced.clear();
				connOn.SetOmitChromaArenaReserveForTest(true);
				for (uint64_t seq = 3; seq <= 4; ++seq)
				{
					TdV2::TdHostConnection::Frame tf{};
					tf.settings = &onFields;
					tf.host = &fakeHostKey;
					tf.seq = seq;
					tf.width = kW;
					tf.height = kH;
					tf.demand = &demand;
					tf.products = &products;
					tf.syncFallback = recordFb;
					connOn.OnFrame(tf);
					connOn.ArmRenderContext(gpu, dispatch.get(), goodImg, nullptr, 24.0, false, recordFb);
					pl_frame outFr{};
					Assert::IsTrue(connOn.ApplyEntrancePicturePass(
						gpu, dispatch.get(), goodImg, outFr, seq, 1.0, 1.0, 0, false, false, recordFb));
				}
				Assert::IsTrue(connOn.StandIns().IsActive(TdV2::StandInKind::GpuScratchShortage),
					L"precondition: chroma ScratchArena shortage must engage StandInKind::GpuScratchShortage");
				Assert::IsTrue(synced["scratch_arena"].engaged,
					L"SEAM-27: TdHostConnection must sync Engaged(\"scratch_arena\") after a chroma ScratchArena shortage");
			}

			// ---- Part 2: Mode::Shadow EnsureArenaReserved failure engages "scratch_arena" and recovery releases it ----
			{
				TdV2::TdHostConnection connShadow;
				struct ScopedConnRelease
				{
					TdV2::TdHostConnection* c = nullptr;
					pl_gpu g = nullptr;
					~ScopedConnRelease() { if (c) c->Release(g); }
				} connShadowGuard{ &connShadow, gpu };

				VpvRenderer::Fields shadowFields;
				shadowFields.temporalDetail = "shadow";

				std::map<std::string, FallbackCatalog::Decision> shadowSynced;
				auto recordShadowFb = [&](const FallbackCatalog::Decision& d)
				{
					if (!d.id.empty())
						shadowSynced[d.id] = d;
				};

				// Step 1: Oversized synthetic descriptor width (> D3D11 max_tex_2d_dim = 16384) forces EnsureArenaReserved
				// to fail cleanly inside ArmRenderContext before touching renderImage textures, engaging "scratch_arena".
				pl_tex_t oversizedStub = *yTex.get();
				oversizedStub.params.w = static_cast<int>(gpu->limits.max_tex_2d_dim) + 256;
				oversizedStub.params.h = 16;
				const pl_frame failImg = makeYcbcrFrame(&oversizedStub, nullptr, oversizedStub.params.w, oversizedStub.params.h);
				pl_frame failImg1Plane = failImg;
				failImg1Plane.num_planes = 1;

				TdV2::TdHostConnection::Frame tfFail{};
				tfFail.settings = &shadowFields;
				tfFail.host = &fakeHostKey;
				tfFail.seq = 5u;
				tfFail.width = oversizedStub.params.w;
				tfFail.height = oversizedStub.params.h;
				tfFail.demand = &demand;
				tfFail.products = &products;
				tfFail.syncFallback = recordShadowFb;
				connShadow.OnFrame(tfFail);
				{
					// Isolate expected pl_tex_create dim-limit warning from the intentional oversized-stub probe.
					std::string oversizedLog;
					fixture.CaptureLog(&oversizedLog);
					struct RestoreCapture
					{
						TargetLutGpuFixture* f = nullptr;
						std::string* s = nullptr;
						~RestoreCapture() { if (f) f->CaptureLog(s); }
					} restoreLog{ &fixture, &logCapture.log };
					connShadow.ArmRenderContext(gpu, dispatch.get(), failImg1Plane, nullptr, 24.0, false, recordShadowFb);
				}

				Assert::IsTrue(shadowSynced["scratch_arena"].engaged,
					L"precondition: failed EnsureArenaReserved in Mode::Shadow must engage \"scratch_arena\"");
				Assert::IsTrue(connShadow.StandIns().IsActive(TdV2::StandInKind::GpuScratchShortage));

				// Step 2: Recovery in Mode::Shadow on valid 64x64 frame (including when CodeUnit == 0 so only EnsureArenaReserved runs,
				// AND on normal 10-bit YCbCr frame!) MUST release "scratch_arena"!
				pl_frame zeroCuImg = makeYcbcrFrame(yTex.get(), uvGoodTex.get(), kW, kH);
				zeroCuImg.repr.bits.sample_depth = 0;
				zeroCuImg.repr.bits.color_depth = 0; // VpvGpu::CodeUnit -> 0.0: tests EnsureArenaReserved recovery branch directly!

				TdV2::TdHostConnection::Frame tfRecover{};
				tfRecover.settings = &shadowFields;
				tfRecover.host = &fakeHostKey;
				tfRecover.seq = 6u;
				tfRecover.width = kW;
				tfRecover.height = kH;
				tfRecover.demand = &demand;
				tfRecover.products = &products;
				tfRecover.syncFallback = recordShadowFb;
				connShadow.OnFrame(tfRecover);
				connShadow.ArmRenderContext(gpu, dispatch.get(), zeroCuImg, nullptr, 24.0, false, recordShadowFb);

				Assert::IsFalse(shadowSynced["scratch_arena"].engaged,
					L"SEAM-27: EnsureArenaReserved recovery in Mode::Shadow must release \"scratch_arena\" immediately");
				Assert::IsFalse(connShadow.StandIns().IsActive(TdV2::StandInKind::GpuScratchShortage),
					L"SEAM-27: EnsureArenaReserved recovery in Mode::Shadow must keep StandInKind::GpuScratchShortage clear");
			}
			AssertCleanLibplaceboLog(logCapture.log, "Seam27");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ParamSsboPoolSingleFrameOverflowGrowthAndThreeFrameTailTrim)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ParamSsboPoolSingleFrameOverflowGrowthAndThreeFrameTailTrim)
		{
			using namespace WarpHelpers;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create WARP D3D11 libplacebo device");
			pl_gpu gpu = fixture.Gpu();
			P2AuditScopedPlDispatch dispatch(fixture.Log(), gpu);
			Assert::IsNotNull(dispatch.get());

			pl_fmt r32f = pl_find_fmt(gpu, PL_FMT_FLOAT, 1, 32, 32,
				static_cast<pl_fmt_caps>(PL_FMT_CAP_SAMPLEABLE | PL_FMT_CAP_RENDERABLE | PL_FMT_CAP_HOST_READABLE));
			Assert::IsNotNull(r32f, L"WARP device must provide sampleable+renderable+host_readable R32F");

			constexpr int kNumTex = 14;
			constexpr int kDispatches = 26;
			static_assert(kDispatches > static_cast<int>(VpvGpu::kMaxParamSsboPoolSlots),
				"GAP-25 must exceed kMaxParamSsboPoolSlots (24) within one frame");

			std::vector<P2AuditScopedPlTex> srvTex;
			srvTex.reserve(kNumTex);
			float zero = 0.0f;
			for (int i = 0; i < kNumTex; ++i)
			{
				pl_tex_params sp{};
				sp.w = 1; sp.h = 1; sp.format = r32f; sp.sampleable = true; sp.initial_data = &zero;
				pl_tex t = pl_tex_create(gpu, &sp);
				Assert::IsNotNull(t);
				srvTex.emplace_back(gpu, t);
			}

			std::vector<P2AuditScopedPlTex> targets;
			targets.reserve(kDispatches);
			for (int idx = 0; idx < kDispatches; ++idx)
			{
				pl_tex_params tp{};
				tp.w = 1; tp.h = 1; tp.format = r32f;
				tp.sampleable = true; tp.renderable = true; tp.host_readable = true;
				pl_tex t = pl_tex_create(gpu, &tp);
				Assert::IsNotNull(t);
				targets.emplace_back(gpu, t);
			}

			VpvGpu::ParamSsboPool ssboPool;
			struct ScopedPoolDestroy
			{
				pl_gpu g = nullptr;
				VpvGpu::ParamSsboPool* p = nullptr;
				~ScopedPoolDestroy() { if (g && p) p->Destroy(g); }
			} poolGuard{ gpu, &ssboPool };

			const char* const kNames[kNumTex] = {
				"t0", "t1", "t2", "t3", "t4", "t5", "t6",
				"t7", "t8", "t9", "t10", "t11", "t12", "t13"
			};
			pl_shader_desc descs[kNumTex] = {};
			for (int i = 0; i < kNumTex; ++i)
				descs[i] = VpvGpu::Sampled(kNames[i], srvTex[static_cast<size_t>(i)].get());

			const char* const kFragBody =
				"float s = texelFetch(t0, ivec2(0), 0).r + texelFetch(t1, ivec2(0), 0).r +\n"
				"          texelFetch(t2, ivec2(0), 0).r + texelFetch(t3, ivec2(0), 0).r +\n"
				"          texelFetch(t4, ivec2(0), 0).r + texelFetch(t5, ivec2(0), 0).r +\n"
				"          texelFetch(t6, ivec2(0), 0).r + texelFetch(t7, ivec2(0), 0).r +\n"
				"          texelFetch(t8, ivec2(0), 0).r + texelFetch(t9, ivec2(0), 0).r +\n"
				"          texelFetch(t10, ivec2(0), 0).r + texelFetch(t11, ivec2(0), 0).r +\n"
				"          texelFetch(t12, ivec2(0), 0).r + texelFetch(t13, ivec2(0), 0).r;\n"
				"color = vec4(s + u_bias, 0.0, 0.0, 1.0);\n";

			// Queue 26 (> 24) spilled dispatches in a single BeginRenderFrame before pl_gpu_finish.
			ssboPool.BeginRenderFrame(1);
			for (int idx = 0; idx < kDispatches; ++idx)
			{
				float uBias = 100.0f * static_cast<float>(idx);
				pl_shader_var vars[1] = { VpvGpu::Var("u_bias", &uBias) };
				const VpvGpu::PassStatus st = VpvGpu::PassFragmentDetailedWithParamSsboOverflow(
					gpu, dispatch.get(), ssboPool, targets[static_cast<size_t>(idx)].get(),
					"gap25_overflow_26", "", kFragBody, descs, kNumTex, vars, 1);
				Assert::IsTrue(st == VpvGpu::PassStatus::Ok,
					L"GAP-25: single-frame > 24 overflow dispatch must return PassStatus::Ok");
			}
			Assert::AreEqual<size_t>(static_cast<size_t>(kDispatches), ssboPool.slots.size(),
				L"GAP-25: pool must dynamically grow to 26 slots for 26 same-frame dispatches");

			pl_gpu_finish(gpu);
			for (int idx = 0; idx < kDispatches; ++idx)
			{
				float px = -1.0f;
				pl_tex_transfer_params dl{};
				dl.tex = targets[static_cast<size_t>(idx)].get();
				dl.ptr = &px;
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				Assert::AreEqual(100.0f * static_cast<float>(idx), px, 1e-4f,
					L"GAP-25: zero intra-frame SSBO overwrite across all 26 targets");
			}

			// Advance across 3 post-spike frames, each running 1 >= 14-SRV spilled dispatch, and verify tail trim back to 24.
			for (uint64_t frame = 2; frame <= 4; ++frame)
			{
				ssboPool.BeginRenderFrame(frame);
				float uBias = 10.0f * static_cast<float>(frame);
				pl_shader_var vars[1] = { VpvGpu::Var("u_bias", &uBias) };
				const VpvGpu::PassStatus st = VpvGpu::PassFragmentDetailedWithParamSsboOverflow(
					gpu, dispatch.get(), ssboPool, targets[0].get(),
					"gap25_overflow_26", "", kFragBody, descs, kNumTex, vars, 1);
				Assert::IsTrue(st == VpvGpu::PassStatus::Ok);
				pl_gpu_finish(gpu);
				float px = -1.0f;
				pl_tex_transfer_params dl{};
				dl.tex = targets[0].get();
				dl.ptr = &px;
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				Assert::AreEqual(uBias, px, 1e-4f);
			}
			Assert::AreEqual<size_t>(24u, ssboPool.slots.size(),
				L"GAP-25: pool must trim overflow tail slots strictly back to 24 after 3 post-spike frames");

			ssboPool.Destroy(gpu);
			Assert::IsFalse(ssboPool.AnyAllocated());
			Assert::IsTrue(ssboPool.slots.empty());
		}
	};
}
