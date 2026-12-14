// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Step-B P13 host, payload, skeleton dynamic chroma-ahead demand, and RebasedPlanes VariantKey{plane=2}
// queued chroma bridge tests:
//   - P13StepBCpuWiringTests [TestCategory("Cpu")]:
//       * Two-plane (P010, P210, NV12, P016) GpuCaptureUnpack::Supports, Contract, and EarlyUploadRowsOf geometry;
//       * Exhaustive DV HDMI tunnel isolation (dvTunnelRaw / dolbyVisionTunnel never routed through GpuCaptureUnpack or RGB unpack);
//       * SkeletonModule dynamic SetChromaAheadWanted(hasAheadChromaConsumer): 0 B / 0 chroma dispatches when idle or luma-only
//         motion/camera consumers run, active on P6 / P10c / TD v2 Chroma / FastObjects ahead demand, immediately lowered on
//         ClearExternalDemand / GpuReleased teardown, and strictly false on OriginalPathway;
//       * RebasedPlanes::AcquireSourceSet stage=0 plane=2 VariantKey{plane=2} queued ahead chroma bridge + visible decline reason.
//   - P13StepBGpuWarpTests [TestCategory("GpuWarp")]:
//       * Pixel-exact GpuCaptureUnpack::Unpack on P010, P210, kNv12, kP016 across padded/unpadded strides on both host-bytes
//         and EarlyUpload rgba8 (H+H/2 / 2*H) routes against an independent integer oracle;
//       * Rejection of mismatched EarlyUpload row height, odd dimensions, and non-4-byte row strides.
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/core/ProductGraph.h>
#include <VP-V/core/QueueWindow.h>
#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/core/SourceRingFeed.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/input/capture/CapturePayload.h>
#include <VP-V/modules/input/capture/CaptureRouteFacts.h>
#include <VP-V/modules/input/capture/CaptureRoutes.h>
#include <VP-V/modules/input/capture/GpuCaptureUnpack.h>
#include <VP-V/modules/input/capture/SourcePlanes.h>
#include <VP-V/modules/input/capture/SourceRing.h>
#include <VP-V/modules/input/capture/VpvTwoPlaneEncoding.h>
#include <VP-V/modules/scaling/rebase/RebasedPlanes.h>

#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace P13StepBTestDetail
	{
		struct ScopedFeedGuard
		{
			const void* host;
			explicit ScopedFeedGuard(const void* h) : host(h) {}
			~ScopedFeedGuard()
			{
				VpSkeleton::SourceRingFeeds::Unregister(host);
				Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(host, false);
			}
		};

		inline uint32_t NextLcg(uint32_t& s)
		{
			s = s * 1664525u + 1013904223u;
			return s;
		}
	}

	TEST_CLASS(P13StepBCpuWiringTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(EarlyUploadRowsAndContractMatchTwoPlaneGeometry)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EarlyUploadRowsAndContractMatchTwoPlaneGeometry)
		{
			Assert::IsTrue(GpuCaptureUnpack::Supports(VideoFrameEncoding::P010));
			Assert::IsTrue(GpuCaptureUnpack::Supports(VideoFrameEncoding::P210));
			Assert::IsTrue(GpuCaptureUnpack::Supports(Vpv::FileEncoding::kNv12));
			Assert::IsTrue(GpuCaptureUnpack::Supports(Vpv::FileEncoding::kP016));
			Assert::IsTrue(GpuCaptureUnpack::Supports(VideoFrameEncoding::V210));
			Assert::IsTrue(GpuCaptureUnpack::Supports(VideoFrameEncoding::UYVY));
			Assert::IsTrue(GpuCaptureUnpack::Supports(VideoFrameEncoding::HDYC));
			Assert::IsFalse(GpuCaptureUnpack::Supports(VideoFrameEncoding::R210));
			Assert::IsFalse(GpuCaptureUnpack::Supports(VideoFrameEncoding::ARGB_8BIT));

			const VideoFrameFormatterOutputContract cP010 = GpuCaptureUnpack::Contract(VideoFrameEncoding::P010);
			Assert::IsTrue(cP010.IsValid());
			Assert::AreEqual(static_cast<int>(VideoFrameSampleRange::LIMITED), static_cast<int>(cP010.sampleRange));
			Assert::AreEqual(uint8_t(10), cP010.colorDepth);
			Assert::AreEqual(uint8_t(6), cP010.bitShift);

			const VideoFrameFormatterOutputContract cNv12 = GpuCaptureUnpack::Contract(Vpv::FileEncoding::kNv12);
			Assert::IsTrue(cNv12.IsValid());
			Assert::AreEqual(static_cast<int>(VideoFrameSampleRange::LIMITED), static_cast<int>(cNv12.sampleRange));
			Assert::AreEqual(uint8_t(8), cNv12.colorDepth);
			Assert::AreEqual(uint8_t(8), cNv12.bitShift);

			const VideoFrameFormatterOutputContract cP016 = GpuCaptureUnpack::Contract(Vpv::FileEncoding::kP016);
			Assert::IsTrue(cP016.IsValid());
			Assert::AreEqual(static_cast<int>(VideoFrameSampleRange::LIMITED), static_cast<int>(cP016.sampleRange));
			Assert::AreEqual(uint8_t(16), cP016.colorDepth);
			Assert::AreEqual(uint8_t(0), cP016.bitShift);

			auto makeExt = [](int h, int earlyRows) {
				Vpv::Capture::PayloadExtension ext;
				ext.earlyHeight = h;
				ext.earlyUploadRows = earlyRows;
				return ext;
			};

			// 4:2:0 two-plane (P010, NV12, P016): H + H/2 = 1620 rows for 1080p.
			const Vpv::Capture::PayloadExtension p420 = makeExt(1080, 1080 + 540);
			Assert::AreEqual(1080, p420.earlyHeight);
			Assert::AreEqual(1620, Vpv::Capture::EarlyUploadRowsOf(p420));

			// 4:2:2 two-plane (P210): 2 * H = 2160 rows for 1080p.
			const Vpv::Capture::PayloadExtension p422 = makeExt(1080, 2160);
			Assert::AreEqual(2160, Vpv::Capture::EarlyUploadRowsOf(p422));

			// Legacy / single-plane fallback when earlyUploadRows == 0 falls back cleanly to earlyHeight.
			const Vpv::Capture::PayloadExtension pLegacy = makeExt(1080, 0);
			Assert::AreEqual(1080, Vpv::Capture::EarlyUploadRowsOf(pLegacy));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(DvTunnelIsolationNeverRoutesThroughGpuCaptureUnpack)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(DvTunnelIsolationNeverRoutesThroughGpuCaptureUnpack)
		{
			using Vpv::Capture::ChooseRoute;
			using Vpv::Capture::ConvertRoute;
			using Vpv::Capture::RouteFacts;

			const VideoFrameEncoding encodings[] = {
				VideoFrameEncoding::R210,
				VideoFrameEncoding::V210,
				VideoFrameEncoding::UYVY,
				VideoFrameEncoding::P010,
				VideoFrameEncoding::P210,
				Vpv::FileEncoding::kNv12,
				Vpv::FileEncoding::kP016
			};

			for (size_t ei = 0; ei < sizeof(encodings) / sizeof(encodings[0]); ++ei)
			{
				const VideoFrameEncoding enc = encodings[ei];
				for (uint32_t mask = 0; mask < 64u; ++mask)
				{
					RouteFacts f;
					f.dolbyVisionTunnel = true;
					f.overrideNone = (mask & 1u) != 0;
					f.displayMode = (mask & 2u) != 0;
					f.rgbWanted = (mask & 4u) != 0;
					f.rgbSupports = true;
					f.nativeRgbUpload = (mask & 8u) != 0;
					f.dvWanted = (mask & 16u) != 0;
					f.dvFailed = (mask & 32u) != 0;
					f.dvSupports = (enc == VideoFrameEncoding::R210 || enc == VideoFrameEncoding::V210);
					// DV HDMI tunnel never sets captureGpuWanted for RGB/tunnel containers; verify RawRgb is impossible.
					f.captureWanted = false;
					f.captureSupports = GpuCaptureUnpack::Supports(enc);

					const ConvertRoute route = ChooseRoute(f);
					Assert::IsTrue(route != ConvertRoute::RawRgb, L"DV HDMI tunnel must never unpack as RawRgb");
					Assert::IsTrue(route != ConvertRoute::RawCapture, L"DV HDMI tunnel without captureWanted must never select RawCapture");
					Assert::IsTrue(route == ConvertRoute::DvAnalyse || route == ConvertRoute::CpuFormatter ||
						route == ConvertRoute::NativeRgbEmpty);
				}
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SkeletonDynamicChromaAheadDemandZeroIdleAndTogglesCleanly)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SkeletonDynamicChromaAheadDemandZeroIdleAndTogglesCleanly)
		{
			int hostTag = 0;
			const void* host = &hostTag;
			P13StepBTestDetail::ScopedFeedGuard guard(host);

			std::shared_ptr<Vpv::Capture::SourceRing> ring = std::make_shared<Vpv::Capture::SourceRing>();
			ring->SetWanted(true);
			Assert::IsFalse(ring->ChromaAheadWanted(), L"idle SourceRing starts with 0 chroma-ahead demand");
			Assert::IsTrue(VpSkeleton::SourceRingFeeds::Register(host, ring));

			Vpv::Skeleton::SkeletonModule skel;
			int ownerMotion = 0, ownerRebase = 0, ownerGrainChroma = 0, ownerTd = 0, ownerFo = 0;

			// 1. Negative control: luma-only ahead consumer (P3 analysis field, aheadDepth = 2) keeps chroma-ahead strictly OFF.
			{
				VpSkeleton::ConsumerDecl c{};
				c.name = "motion.field.test";
				c.aheadDepth = 2;
				c.count = 1;
				c.consumes[0].product = VpSkeleton::kP3AnalysisField;
				c.consumes[0].lag = 0;
				std::vector<VpSkeleton::ConsumerDecl> decls(1, c);
				std::vector<VpSkeleton::ProductId> prods;
				skel.SetRaisingExternalDemandWithAhead(host, &ownerMotion, decls, prods, "motion-test", 2, "motion.field.test");
				Assert::IsFalse(ring->ChromaAheadWanted(), L"luma-only ahead consumer must allocate 0 chroma-ahead");
			}

			// 2. P6 EntranceAhead consumer raises chroma-ahead to true, and ClearExternalDemand lowers it immediately.
			{
				VpSkeleton::ConsumerDecl c{};
				c.name = "rebase.ahead.test";
				c.aheadDepth = 1;
				c.count = 1;
				c.consumes[0].product = VpSkeleton::kP6EntranceAhead;
				std::vector<VpSkeleton::ConsumerDecl> decls(1, c);
				std::vector<VpSkeleton::ProductId> prods;
				skel.SetRaisingExternalDemandWithAhead(host, &ownerRebase, decls, prods, "p6-ahead", 1, "P6 EntranceAhead");
				Assert::IsTrue(ring->ChromaAheadWanted(), L"P6 EntranceAhead must enable chroma-ahead");
				skel.ClearExternalDemand(host, &ownerRebase);
				Assert::IsFalse(ring->ChromaAheadWanted(), L"withdrawing P6 EntranceAhead must lower chroma-ahead back to false");
			}

			// 3. P10c GrainSplitChroma ahead consumer raises chroma-ahead to true and withdraws cleanly.
			{
				VpSkeleton::ConsumerDecl c{};
				c.name = "grain.chroma.ahead";
				c.aheadDepth = 1;
				c.count = 1;
				c.consumes[0].product = VpSkeleton::kP10cGrainSplitChroma;
				std::vector<VpSkeleton::ConsumerDecl> decls(1, c);
				std::vector<VpSkeleton::ProductId> prods;
				skel.SetRaisingExternalDemandWithAhead(host, &ownerGrainChroma, decls, prods, "p10c-ahead", 1, "P10c Chroma");
				Assert::IsTrue(ring->ChromaAheadWanted(), L"P10c ahead must enable chroma-ahead");
				skel.ClearExternalDemand(host, &ownerGrainChroma);
				Assert::IsFalse(ring->ChromaAheadWanted());
			}

			// 4. TD v2 Chroma ("temporal detail") and FastObjects ("fast objects") ahead consumer names raise chroma-ahead, and OriginalPathway forces it OFF.
			{
				VpSkeleton::ConsumerDecl td{};
				td.name = "temporal detail";
				td.aheadDepth = 2;
				std::vector<VpSkeleton::ConsumerDecl> decls(1, td);
				std::vector<VpSkeleton::ProductId> prods;
				skel.SetRaisingExternalDemandWithAhead(host, &ownerTd, decls, prods, "td-v2-chroma", 2, "temporal detail");
				Assert::IsTrue(ring->ChromaAheadWanted(), L"temporal detail ahead must enable chroma-ahead");

				Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(host, true);
				VpSkeleton::ConsumerDecl fo{};
				fo.name = "fast objects";
				fo.aheadDepth = 1;
				std::vector<VpSkeleton::ConsumerDecl> foDecls(1, fo);
				skel.SetRaisingExternalDemandWithAhead(host, &ownerFo, foDecls, prods, "fast-objects", 1, "fast objects");
				Assert::IsFalse(ring->ChromaAheadWanted(), L"OriginalPathway must force chroma-ahead strictly to 0 dispatches");

				Vpv::Hub::ExtensionHub::Instance().NoteOriginalPathway(host, false);
				skel.SetRaisingExternalDemandWithAhead(host, &ownerFo, foDecls, prods, "fast-objects", 1, "fast objects");
				Assert::IsTrue(ring->ChromaAheadWanted(), L"leaving OriginalPathway restores active chroma-ahead demand");

				// Lifecycle GpuReleased teardown clears all external demand and drops chroma-ahead to false.
				RendererExtension::LifecycleFacts lc{};
				lc.host = host;
				lc.kind = RendererExtension::Lifecycle::GpuReleased;
				skel.OnLifecycle(lc);
				Assert::IsFalse(ring->ChromaAheadWanted(), L"GpuReleased teardown must reset chroma-ahead to false");
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RebasedPlanesAcquireSourceSetBridgesQueuedChromaVariantAndReportsDecline)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RebasedPlanesAcquireSourceSetBridgesQueuedChromaVariantAndReportsDecline)
		{
			int hostTag = 0;
			pl_tex_t fakeLuma{}, fakeCurrentChroma{}, fakeQueuedChroma{};
			fakeLuma.params.w = 1920;
			fakeLuma.params.h = 1080;
			fakeCurrentChroma.params.w = 960;
			fakeCurrentChroma.params.h = 540;
			fakeQueuedChroma.params.w = 960;
			fakeQueuedChroma.params.h = 540;
			struct ForgetHostGuard
			{
				const void* h;
				~ForgetHostGuard() { Vpv::Capture::SourcePlanes::Forget(h); }
			} forgetGuard{ &hostTag };

			auto currentFacts = std::make_shared<Vpv::Capture::SourcePlaneSet>();
			currentFacts->seq = 10;
			currentFacts->planes = 2;
			currentFacts->tex[0] = &fakeLuma;
			currentFacts->tex[1] = &fakeCurrentChroma;
			currentFacts->shiftX[1] = -0.5f;
			currentFacts->shiftY[1] = 0.0f;

			auto queuedLumaOnlyFacts = std::make_shared<Vpv::Capture::SourcePlaneSet>();
			queuedLumaOnlyFacts->seq = 11;
			queuedLumaOnlyFacts->planes = 2;
			queuedLumaOnlyFacts->tex[0] = &fakeLuma;
			queuedLumaOnlyFacts->tex[1] = nullptr;

			auto queuedWithChromaFacts = std::make_shared<Vpv::Capture::SourcePlaneSet>(*queuedLumaOnlyFacts);
			queuedWithChromaFacts->planes = 2;
			queuedWithChromaFacts->tex[1] = &fakeQueuedChroma;
			queuedWithChromaFacts->shiftX[1] = -0.5f;
			queuedWithChromaFacts->shiftY[1] = 0.0f;

			// Obtain the canonical private FactsTag() legitimately via real SourcePlanes::MakeOwnerFill().
			Vpv::Capture::SourcePlanes::Offer(&hostTag, *currentFacts);
			VpSkeleton::SkeletonMemo probeMemo;
			probeMemo.SetHost(&hostTag);
			probeMemo.SetRenderThread(std::this_thread::get_id());
			probeMemo.SetGpuDispatcherPresent(true);
			probeMemo.SetGpuBudget(true, uint64_t(64) << 20);
			VpSkeleton::OwnerFillRequest probeReq{};
			probeReq.host = &hostTag;
			probeReq.id = VpSkeleton::kP13SourceRing;
			probeReq.seq = 10;
			probeReq.form = VpSkeleton::AcquireForm::Gpu;
			VpSkeleton::OwnerFillOutput probeOut{};
			Assert::IsTrue(Vpv::Capture::SourcePlanes::MakeOwnerFill().fill(probeReq, probeMemo, probeOut));
			const void* factsTag = probeOut.gpu.textureSet;
			Assert::IsNotNull(factsTag);
			Vpv::Capture::SourcePlanes::Forget(&hostTag);

			int plane0Calls = 0, plane2Calls = 0;
			VpSkeleton::SkeletonMemo memo;
			memo.SetHost(&hostTag);
			memo.SetRenderThread(std::this_thread::get_id());
			memo.SetGpuDispatcherPresent(true);
			memo.SetGpuBudget(true, uint64_t(64) << 20);

			VpSkeleton::OwnerFill p13Fill{};
			p13Fill.variantAxes = VpSkeleton::VariantKey::kAxisPlane;
			p13Fill.fill = [&](const VpSkeleton::OwnerFillRequest& req, VpSkeleton::SkeletonMemo&, VpSkeleton::OwnerFillOutput& ans) -> bool {
				if (req.variant.plane == 0 || req.variant.plane == 1)
				{
					++plane0Calls;
					ans.gpu.resource = &fakeLuma;
					ans.gpu.width = 1920;
					ans.gpu.height = 1080;
					ans.gpu.textureSet = factsTag;
					ans.gpu.keepAlive = (req.seq == 10) ? currentFacts : queuedLumaOnlyFacts;
					return true;
				}
				if (req.variant.plane == 2)
				{
					++plane2Calls;
					if (req.seq == 11)
					{
						ans.gpu.resource = &fakeQueuedChroma;
						ans.gpu.width = 960;
						ans.gpu.height = 540;
						ans.gpu.textureSet = factsTag;
						ans.gpu.keepAlive = queuedWithChromaFacts;
						return true;
					}
					ans.declineReason = "p13: chroma ahead not built";
					return false;
				}
				ans.declineReason = "unexpected plane";
				return false;
			};
			const auto reg = memo.RegisterOwnerFill(VpSkeleton::kP13SourceRing, VpSkeleton::AcquireForm::Gpu,
				Vpv::Capture::SourcePlanes::kUnit, std::move(p13Fill));
			Assert::IsTrue(reg == VpSkeleton::SkeletonMemo::Registration::Registered);
			memo.OnSeal(10);

			// Current frame (seq = 10): AcquireSourceSet queries VariantKey{plane=2} first (declined since seq != 11),
			// then falls back to default plane=0 and reads plane 2 from currentFacts->tex[1].
			const VpRebase::RebasedPlanes::SourceSetRef cur =
				VpRebase::RebasedPlanes::AcquireSourceSet(memo, &hostTag, 10, 0, 2, 0, 0);
			Assert::IsTrue(cur.first == &fakeCurrentChroma);
			Assert::IsTrue(cur.why.empty());
			Assert::AreEqual(1, plane2Calls);
			Assert::AreEqual(1, plane0Calls);

			// Queued ahead frame (seq = 11): AcquireSourceSet queries VariantKey{plane=2} directly and gets fakeQueuedChroma without falling back.
			const VpRebase::RebasedPlanes::SourceSetRef ahead =
				VpRebase::RebasedPlanes::AcquireSourceSet(memo, &hostTag, 11, 0, 2, 0, 0);
			Assert::IsTrue(ahead.first == &fakeQueuedChroma);
			Assert::IsNotNull(ahead.facts);
			Assert::AreEqual(-0.5f, ahead.facts->shiftX[1], 1e-6f);
			Assert::AreEqual(0.0f, ahead.facts->shiftY[1], 1e-6f);
			Assert::IsTrue(ahead.why.empty());
			Assert::AreEqual(2, plane2Calls);
			Assert::AreEqual(1, plane0Calls);

			// Negative control (seq = 12): P13 declines VariantKey{plane=2} visibly when chroma-ahead was not built.
			const VpRebase::RebasedPlanes::SourceSetRef declined =
				VpRebase::RebasedPlanes::AcquireSourceSet(memo, &hostTag, 12, 0, 2, 0, 0);
			Assert::IsNull(declined.first);
			Assert::IsTrue(declined.why.find("no plane 2") != std::string::npos);
			Assert::IsTrue(declined.why.find("p13: chroma ahead not built") != std::string::npos);
		}
	};

	TEST_CLASS(P13StepBGpuWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCaptureUnpackTwoPlaneFormatsMatchIndependentIntegerOracleBothRoutes)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCaptureUnpackTwoPlaneFormatsMatchIndependentIntegerOracleBothRoutes)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);
			pl_gpu gpu = fixture.Gpu();
			GpuCaptureUnpack unpack(fixture.Log(), gpu);
			unpack.SetHostReadableForTest(true);

			struct Case
			{
				VideoFrameEncoding enc;
				bool is8Bit;
				bool is420;
				const wchar_t* label;
			};
			const Case cases[] = {
				{ VideoFrameEncoding::P010, false, true, L"P010" },
				{ VideoFrameEncoding::P210, false, false, L"P210" },
				{ Vpv::FileEncoding::kNv12, true, true, L"NV12" },
				{ Vpv::FileEncoding::kP016, false, true, L"P016" }
			};

			const int w = 64;
			const int h = 36;
			uint32_t seed = 0x51a7beefu;
			pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba8);

			for (size_t ci = 0; ci < sizeof(cases) / sizeof(cases[0]); ++ci)
			{
				const Case& c = cases[ci];
				const size_t padList[] = { 0u, 16u };
				for (size_t pi = 0; pi < 2u; ++pi)
				{
					const size_t minRow = c.is8Bit ? static_cast<size_t>(w) : static_cast<size_t>(w) * 2u;
					const size_t rowBytes = minRow + padList[pi];
					const int chromaRows = c.is420 ? (h / 2) : h;
					const int totalRows = h + chromaRows;
					std::vector<uint8_t> raw(rowBytes * static_cast<size_t>(totalRows), 0u);
					for (size_t i = 0; i < raw.size(); ++i)
						raw[i] = static_cast<uint8_t>(P13StepBTestDetail::NextLcg(seed) >> 16);

					// Independent integer oracle matching GpuCaptureUnpack's native plane contract:
					//   - Plane 0 (R16): W x H; Plane 1 (RG16): (W/2) x chromaRows (H/2 for 4:2:0, H for 4:2:2)
					//   - 16-bit two-plane: exact 16-bit little-endian words masked with word_mask (0xFFC0 for P010/P210, 0xFFFF for P016)
					//   - 8-bit NV12: exact MSB-aligned (v8 << 8) matching GpuCaptureUnpack::OutputContract bitShift = 8
					const uint16_t wordMask = (c.enc == Vpv::FileEncoding::kP016) ? 0xFFFFu : 0xFFC0u;
					std::vector<uint16_t> expY(static_cast<size_t>(w) * static_cast<size_t>(h));
					std::vector<uint16_t> expUv(static_cast<size_t>(w) * static_cast<size_t>(chromaRows));
					for (int y = 0; y < h; ++y)
					{
						const uint8_t* yRow = raw.data() + static_cast<size_t>(y) * rowBytes;
						for (int x = 0; x < w; ++x)
						{
							if (c.is8Bit)
							{
								const uint16_t v = yRow[x];
								expY[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>(v << 8);
							}
							else
							{
								const uint16_t lo = yRow[2 * x];
								const uint16_t hi = yRow[2 * x + 1];
								expY[static_cast<size_t>(y) * w + x] = static_cast<uint16_t>((lo | (hi << 8)) & wordMask);
							}
						}
					}
					for (int cy = 0; cy < chromaRows; ++cy)
					{
						const uint8_t* uvRow = raw.data() + static_cast<size_t>(h + cy) * rowBytes;
						for (int cx = 0; cx < w / 2; ++cx)
						{
							uint16_t cb = 0, cr = 0;
							if (c.is8Bit)
							{
								const uint16_t u8 = uvRow[2 * cx];
								const uint16_t v8 = uvRow[2 * cx + 1];
								cb = static_cast<uint16_t>(u8 << 8);
								cr = static_cast<uint16_t>(v8 << 8);
							}
							else
							{
								cb = static_cast<uint16_t>((uvRow[4 * cx] | (uint16_t(uvRow[4 * cx + 1]) << 8)) & wordMask);
								cr = static_cast<uint16_t>((uvRow[4 * cx + 2] | (uint16_t(uvRow[4 * cx + 3]) << 8)) & wordMask);
							}
							expUv[static_cast<size_t>(cy) * w + 2 * cx] = cb;
							expUv[static_cast<size_t>(cy) * w + 2 * cx + 1] = cr;
						}
					}

					struct PlTexGuard
					{
						pl_gpu g = nullptr;
						pl_tex tex = nullptr;
						~PlTexGuard() { if (g && tex) pl_tex_destroy(g, &tex); }
					};
					struct PlTexPairGuard
					{
						pl_gpu g = nullptr;
						pl_tex tex[2] = { nullptr, nullptr };
						~PlTexPairGuard()
						{
							if (g)
							{
								pl_tex_destroy(g, &tex[0]);
								pl_tex_destroy(g, &tex[1]);
							}
						}
					} planesGuard{ gpu };
					pl_tex (&planes)[2] = planesGuard.tex;
					auto verifyPlanes = [&]() {
						Assert::IsNotNull(planes[0]);
						Assert::IsNotNull(planes[1]);
						Assert::AreEqual(w, planes[0]->params.w);
						Assert::AreEqual(h, planes[0]->params.h);
						Assert::AreEqual(w / 2, planes[1]->params.w);
						Assert::AreEqual(chromaRows, planes[1]->params.h);

						std::vector<uint16_t> gotY(expY.size()), gotUv(expUv.size());
						pl_tex_transfer_params dlY{};
						dlY.tex = planes[0];
						dlY.ptr = gotY.data();
						Assert::IsTrue(pl_tex_download(gpu, &dlY));

						pl_tex_transfer_params dlUv{};
						dlUv.tex = planes[1];
						dlUv.ptr = gotUv.data();
						Assert::IsTrue(pl_tex_download(gpu, &dlUv));

						for (size_t k = 0; k < expY.size(); ++k)
							Assert::AreEqual(expY[k], gotY[k], c.label);
						for (size_t k = 0; k < expUv.size(); ++k)
							Assert::AreEqual(expUv[k], gotUv[k], c.label);
					};

					// Route 1: Direct host-bytes upload inside GpuCaptureUnpack::Unpack.
					Assert::IsTrue(unpack.Unpack(c.enc, raw.data(), rowBytes, w, h, planes, nullptr),
						ExtendedRangeGpuProbe::ToWide(unpack.Error()).c_str());
					verifyPlanes();

					// Route 2: Pre-uploaded EarlyUpload rgba8 texture of (rowBytes / 4) x (h + chromaRows).
					pl_tex_params ep{};
					ep.w = static_cast<int>(rowBytes / 4u);
					ep.h = totalRows;
					ep.format = rgba8;
					ep.sampleable = true;
					ep.host_writable = true;
					PlTexGuard earlyGuard{ gpu, pl_tex_create(gpu, &ep) };
					Assert::IsNotNull(earlyGuard.tex);

					pl_tex_transfer_params up{};
					up.tex = earlyGuard.tex;
					up.ptr = raw.data();
					up.row_pitch = rowBytes;
					Assert::IsTrue(pl_tex_upload(gpu, &up));

					Assert::IsTrue(unpack.Unpack(c.enc, nullptr, rowBytes, w, h, planes, earlyGuard.tex),
						ExtendedRangeGpuProbe::ToWide(unpack.Error()).c_str());
					verifyPlanes();
				}
			}
			AssertCleanLibplaceboLog(plLog);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(GpuCaptureUnpackRejectsMismatchedEarlyUploadRowsAndUnalignedStride)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(GpuCaptureUnpackRejectsMismatchedEarlyUploadRowsAndUnalignedStride)
		{
			std::string plLog;
			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo WARP test device");
			fixture.CaptureLog(&plLog);
			pl_gpu gpu = fixture.Gpu();
			GpuCaptureUnpack unpack(fixture.Log(), gpu);

			struct PlTexGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex = nullptr;
				~PlTexGuard() { if (g && tex) pl_tex_destroy(g, &tex); }
			};
			struct PlTexPairGuard
			{
				pl_gpu g = nullptr;
				pl_tex tex[2] = { nullptr, nullptr };
				~PlTexPairGuard()
				{
					if (g)
					{
						pl_tex_destroy(g, &tex[0]);
						pl_tex_destroy(g, &tex[1]);
					}
				}
			} planesGuard{ gpu };
			pl_tex (&planes)[2] = planesGuard.tex;
			std::vector<uint8_t> raw(256u * 96u, 0u);

			// 1. Odd height on 4:2:0 P010 is rejected with a visible error.
			Assert::IsFalse(unpack.Unpack(VideoFrameEncoding::P010, raw.data(), 128u, 64, 35, planes, nullptr));
			Assert::IsFalse(unpack.Error().empty());

			// 2. Non-4-byte row stride on NV12 (e.g. width 66 -> rowBytes 66, 66 % 4 != 0) is rejected cleanly for CPU fallback.
			Assert::IsFalse(unpack.Unpack(Vpv::FileEncoding::kNv12, raw.data(), 66u, 66, 36, planes, nullptr));
			Assert::IsTrue(unpack.Error().find("bad frame geometry") != std::string::npos);

			// 3. EarlyUpload texture carrying only luma height (H = 36 instead of H + H/2 = 54) is rejected on P010.
			pl_fmt rgba8 = pl_find_fmt(gpu, PL_FMT_UNORM, 4, 8, 8, PL_FMT_CAP_SAMPLEABLE);
			Assert::IsNotNull(rgba8);
			pl_tex_params ep{};
			ep.w = 32;   // 128 / 4
			ep.h = 36;   // missing the 18 chroma rows!
			ep.format = rgba8;
			ep.sampleable = true;
			ep.host_writable = true;
			PlTexGuard shortEarlyGuard{ gpu, pl_tex_create(gpu, &ep) };
			Assert::IsNotNull(shortEarlyGuard.tex);

			Assert::IsFalse(unpack.Unpack(VideoFrameEncoding::P010, nullptr, 128u, 64, 36, planes, shortEarlyGuard.tex));
			Assert::IsTrue(unpack.Error().find("the uploaded frame's size differs") != std::string::npos);
			AssertCleanLibplaceboLog(plLog);
		}
	};
}
