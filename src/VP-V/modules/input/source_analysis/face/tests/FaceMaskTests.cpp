// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face (brief C):
//   - FaceMaskContractTests: fixed ProductId 37 (kFaceMask), lag-0 CPU record size rule, Derived/not-jobbed class,
//     catalog owner ("input/source_analysis/face") + 5 declared readers, FallbackCatalog "product.face_mask".
//   - FaceMaskCpuStageTests: BuildModelInput (SourceFrameView::MsbAlign), DecodeYuNet + NMS, RasterCells / RasterSoft,
//     Pack() kTruncated flag even when caller flags == 0, View validation.
//   - FaceMaskProducerRegressionTests (pure CPU, runs in every default CPU sweep without VP_FACE_MODEL):
//       * Pending-open status line ("faces: on (pending open)") before first frame;
//       * Visible failure telemetry (Rule 4) for InferenceFailed, BadGeometry, and NoSource even with 0 Acquire readers;
//       * Non-float ONNX output tensor (INT32) fails closed visibly as InferenceFailed (zero OOB);
//       * Producer::Reset() clears monotonic sequence tracking across restarts so Lookup(1) after seq=100 returns
//         pending (ReadbackPending) instead of latching Absence::NotRun / OwnerDeclined;
//       * End-to-end producer > kMaxFaces truncation counter and kTruncated payload flag;
//       * Threaded worker mailbox skip non-vacuity (asserts skipped > 0 and Absence::NotRun visibility);
//       * Missing runtime / missing model visible absences.
//   - FaceMaskDefaultOffAndSkeletonTests (pure CPU, runs in every default CPU sweep):
//       * Settings parsing with explicit analysis_lane = on / off / shadow and Original pathway;
//       * Real SkeletonModule::Reconcile + ApplyFace + Refresh + OnQueue integration:
//         (a) default config -> NoOwnerFill, no "face" tap sink, no "faces:" status line;
//         (b) face_detect = on with analysis_lane = off -> stays OFF;
//         (c) face_detect = on + analysis_lane = on + Original pathway -> forced OFF;
//         (d) live on -> off & teardown -> removes tap sink and owner fill, joins worker cleanly;
//         (e) SkeletonModule::OnQueue Reset clears face producer monotonic seq tracking across restarts;
//         (f) VpvSchemaValidation (face_detect valid/invalid) & the settings model the "expert.face_detect" control drives
//             (on / key removed / Original; the dialog itself is VpvConfigTests testFaceDetectDeveloperControl).
//   - FaceMaskModelCorpusTests (Category "Corpus", guarded 1:1 by HardwarePrerequisites::RequireOrSkip(Kind::Corpus)):
//       * Real YuNet ONNX weights (VP_FACE_MODEL) on procedural two-face and no-face 1080p fixtures, OwnerFill, and
//         threaded skip non-vacuity.

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <Windows.h>
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <ConfigFile.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/LaneSpareWork.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>
#include <VP-V/tests/support/HardwarePrerequisites.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <mutex>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		namespace RE = RendererExtension;
		namespace Tap = VpFrameAnalysis::SourceFrameTap;

		std::wstring FaceWide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		FaceMask::DetectorConfig CpuModelConfig(const std::wstring& modelPath, int maxModelWidth = 640)
		{
			FaceMask::DetectorConfig c;
			c.backend = FaceMask::Backend::Cpu;
			c.runtimeDir = FaceFixture::RuntimeDir();
			c.modelPath = modelPath;
			c.maxModelWidth = maxModelWidth;
			return c;
		}

		FaceMask::DetectorConfig RealYuNetCpuConfig()
		{
			return CpuModelConfig(FaceFixture::ModelPath(), 640);
		}

		bool LoadTempConfigFile(const std::string& text, ConfigFile& out)
		{
			static std::atomic<uint32_t> seq{ 0 };
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string path = std::string(dir) + "vp-face-cfg-" + std::to_string(GetCurrentProcessId()) + "-" +
				std::to_string(++seq) + ".cfg";
			{
				std::ofstream f(path, std::ios::binary | std::ios::trunc);
				f << text;
			}
			const bool ok = out.Load(path, ConfigFile::ReadPolicy::Fresh);
			std::remove(path.c_str());
			return ok;
		}

		Vpv::Skeleton::Settings ParseFaceSkeletonCfg(const std::string& text)
		{
			ConfigFile cfg;
			Assert::IsTrue(LoadTempConfigFile(text, cfg), L"temporary configuration loads");
			return Vpv::Skeleton::Parse(cfg);
		}

		bool ContainsLinePart(const std::vector<std::string>& lines, const char* needle)
		{
			for (const std::string& l : lines)
				if (l.find(needle) != std::string::npos)
					return true;
			return false;
		}

		bool HasEngagedFallbackId(const std::vector<std::string>& lines, const char* id)
		{
			const std::string prefix = std::string(id) + ": ";
			for (const std::string& l : lines)
				if (l.compare(0, prefix.size(), prefix) == 0)
					return true;
			return false;
		}

		// Synthetic head buffers: every anchor score 0 except explicitly populated anchors.
		struct SyntheticHeads {
			std::vector<float> cls[3], obj[3], bbox[3];
			int w, h;
			SyntheticHeads(int mw, int mh) : w(mw), h(mh)
			{
				static const int s[3] = { 8, 16, 32 };
				for (int i = 0; i < 3; ++i)
				{
					const size_t n = size_t(mw / s[i]) * size_t(mh / s[i]);
					cls[i].assign(n, 0.0f);
					obj[i].assign(n, 0.0f);
					bbox[i].assign(4 * n, 0.0f);
				}
			}
			void Put(int head, int r, int c, float clsV, float objV, float b0, float b1, float b2, float b3)
			{
				static const int s[3] = { 8, 16, 32 };
				const size_t k = size_t(r) * size_t(w / s[head]) + size_t(c);
				cls[head][k] = clsV;
				obj[head][k] = objV;
				float* b = &bbox[head][4 * k];
				b[0] = b0;
				b[1] = b1;
				b[2] = b2;
				b[3] = b3;
			}
			FaceMask::HeadOutputs View() const
			{
				FaceMask::HeadOutputs o;
				for (int i = 0; i < 3; ++i)
				{
					o.cls[i] = cls[i].data();
					o.obj[i] = obj[i].data();
					o.bbox[i] = bbox[i].data();
					o.count[i] = cls[i].size();
				}
				return o;
			}
		};

		// Minimal self-contained host harness driving SkeletonModule + ResyncExtension on pure CPU.
		struct FaceSkeletonHarness
		{
			struct HostStub
			{
				VpResync::Shadow resync;
				VpResync::Drive resyncDrive;
				Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
			};

			std::string cfgPath;
			std::atomic<uint64_t> clockUs{ 1000 };
			Vpv::Skeleton::SkeletonModule sk;
			Vpv::Resync::ResyncExtension resync;
			HostStub hostObj;

			explicit FaceSkeletonHarness(const std::string& initialCfg)
				: cfgPath(MakeCfgPath()),
				  sk([this](ConfigFile& c) { return c.Load(cfgPath, ConfigFile::ReadPolicy::Fresh); },
				     [this]() { return clockUs.fetch_add(100) + 100u; })
			{
				sk.SetWorkerThreadsForTesting(false);
				WriteCfg(initialCfg);
				RE::LifecycleFacts rf;
				rf.host = &hostObj;
				rf.kind = RE::Lifecycle::SettingsApplied;
				rf.subject = "on";
				resync.OnLifecycle(rf);
			}

			~FaceSkeletonHarness()
			{
				RE::LifecycleFacts f;
				f.host = &hostObj;
				f.kind = RE::Lifecycle::GpuReleased;
				sk.OnLifecycle(f);
				Tap::UnregisterAll(&hostObj);
				std::remove(cfgPath.c_str());
			}

			static std::string MakeCfgPath()
			{
				static std::atomic<uint32_t> n{ 0 };
				char dir[MAX_PATH] = {};
				GetTempPathA(MAX_PATH, dir);
				return std::string(dir) + "vp-face-skel-" + std::to_string(GetCurrentProcessId()) + "-" +
					std::to_string(++n) + ".cfg";
			}

			void WriteCfg(const std::string& text)
			{
				std::ofstream out(cfgPath, std::ios::binary | std::ios::trunc);
				out << text;
			}

			const void* Host() const { return &hostObj; }

			void ApplySettings(int originalCode = 0)
			{
				RE::LifecycleFacts f;
				f.host = &hostObj;
				f.kind = RE::Lifecycle::SettingsApplied;
				f.code = originalCode;
				sk.OnLifecycle(f);
			}

			void DriveFrame(int64_t seq)
			{
				RE::IngressContext ic;
				ic.host = &hostObj;
				ic.seq = seq;
				ic.queueGeneration = 1;
				ic.stateKey = 0x1000;
				ic.formatKey = 7;
				ic.frameCounter = seq;
				ic.timestamp = seq * 1000;
				ic.ticksPerSecond = 24000;
				ic.measuredRateHz = 24.0;
				resync.OnIngress(ic);

				clockUs.fetch_add(40000);
				RE::FrameContext fc;
				fc.host = &hostObj;
				fc.phase = RE::FramePhase::Begin;
				fc.seq = seq;
				resync.OnFrame(fc);
				Assert::IsFalse(sk.OnFrame(fc));

				RE::FrameContext ac;
				ac.host = &hostObj;
				ac.phase = RE::FramePhase::AfterRender;
				ac.seq = seq;
				Assert::IsFalse(sk.OnFrame(ac));
			}

			std::vector<std::string> Status(RE::StatusKind kind)
			{
				std::vector<std::string> lines;
				RE::Context c;
				c.host = &hostObj;
				sk.OnStatus(c, kind, lines, nullptr, nullptr);
				return lines;
			}

			std::string StatusCommand()
			{
				std::string reply;
				RE::Context c;
				c.host = &hostObj;
				(void)sk.OnCommand(c, "skeleton", "status", reply);
				return reply;
			}
		};
	}

	TEST_CLASS(FaceMaskContractTests)
	{
	public:
		TEST_METHOD(FaceMaskIsId37AppendedAtTheEndAndEveryOlderIdKeepsItsNumber)
		{
			using namespace VpSkeleton;
			Assert::AreEqual(37, int(kFaceMask));
			Assert::AreEqual(38, int(kRebasedPlanes), L"CF-D D1 appended rebased_planes after it (append-only)");
			Assert::AreEqual(39, int(kP10dSingleSplitD), L"F34 M3 appended grain.split.d after rebased_planes (append-only)");
			Assert::AreEqual(40, int(kSceneCamera), L"Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s6) appended scene_camera (append-only)");
			Assert::AreEqual(41, int(kSkeletonProductEnd));
			Assert::AreEqual(36, int(kCameraFitField), L"the id before it is unchanged");
			Assert::AreEqual(35, int(kP10gGrainLevel));
			Assert::AreEqual(29, int(kSourceGeometry));
			Assert::AreEqual(9, int(kP8CameraLabels), L"P8 is untouched: face.mask is a new product, not a P8 field");
			const Registry reg = SkeletonProducts();
			const char* why = nullptr;
			Assert::IsTrue(reg.Validate(&why), why ? FaceWide(why).c_str() : L"registry valid");
			Assert::AreEqual(size_t(kSkeletonProductEnd), reg.Size());
			Assert::AreEqual(std::string("face.mask"), std::string(reg.Get(kFaceMask).token));
		}

		TEST_METHOD(FaceMaskDeclIsLagZeroSourceFrameCpuAndItsSizeRuleIsThePayload)
		{
			using namespace VpSkeleton;
			const Registry reg = SkeletonProducts();
			const ProductDecl& d = reg.Get(kFaceMask);
			Assert::AreEqual(0, int(d.inputCount), L"no product input: made from the decoded source itself");
			Assert::IsTrue(d.sourceFrame, L"reads the source frame (lag 0)");
			Assert::IsTrue(d.backend == Backend::Cpu, L"published as a CPU record");
			Assert::IsTrue(d.residency == Residency::SystemRam);
			Assert::AreEqual(uint32_t(FaceMask::kFixedBytes), d.size.fixedBytes, L"fixed part = header + boxes");
			const int sizes[4][2] = { { 1920, 1080 }, { 3840, 2160 }, { 1280, 720 }, { 1918, 1077 } };
			for (const auto& s : sizes)
			{
				Dims dims;
				dims.width = uint32_t(s[0]);
				dims.height = uint32_t(s[1]);
				FaceMask::Grid g;
				g.width = s[0];
				g.height = s[1];
				Assert::AreEqual(uint64_t(g.PayloadBytes()), BytesOf(d.size, dims), L"declared size == Pack() size");
			}
			FaceMask::Grid g;
			g.width = 1920;
			g.height = 1080;
			Assert::AreEqual(120, g.CellsW());
			Assert::AreEqual(68, g.CellsH());
			Assert::AreEqual(480, g.SoftW());
			Assert::AreEqual(270, g.SoftH());
		}

		TEST_METHOD(FaceMaskIsDerivedNotJobbedOwnedByTheFaceUnitAndHasFiveDeclaredReaders)
		{
			using namespace VpSkeleton;
			using namespace VpSkeleton::Catalog;
			const StaticClass c = StaticClassOf(kFaceMask);
			Assert::IsTrue(c.classed && c.cls == JobClass::Derived && !c.jobbed, L"Derived, not jobbed (owner fill, reader-driven)");
			const ProductRow* row = RowOf(kFaceMask);
			Assert::IsNotNull(row);
			Assert::AreEqual(std::string(FaceMask::kUnitPath), std::string(row->unit));
			Assert::AreEqual(FaceMask::kUnitVersion, row->unitVersion);
			std::vector<const ConsumerRow*> declaredRows;
			for (const ConsumerRow& r : ConsumerRows())
			{
				for (size_t k = 0; k < r.decl.count; ++k)
				{
					if (r.decl.consumes[k].product == kFaceMask)
					{
						declaredRows.push_back(&r);
						break;
					}
				}
			}
			Assert::AreEqual(size_t(5), declaredRows.size(), L"TD luma, TD chroma, scaler, sharpening, dither");
			for (const ConsumerRow* r : declaredRows)
			{
				Assert::AreEqual(std::string(FaceMask::kFallbackId), std::string(r->fallbackId));
				// FP4: the temporal-detail face readers (rows 32 / 33) are read by the TD host unit (shadow, face_detect on), so they are wired;
				// the scaler / sharpening / dither readers stay declared only until wired with their own switch.
				const bool tdFamily = r->family != nullptr && std::string(r->family) == "temporal detail";
				if (tdFamily)
					Assert::IsNull(UnwiredConsumerOf(r->decl.id), (FaceWide(r->decl.name) + L": wired by the TD host unit (FP4)").c_str());
				else
					Assert::IsNotNull(UnwiredConsumerOf(r->decl.id), (FaceWide(r->decl.name) + L": declared only until wired with its own switch").c_str());
				Assert::IsNotNull(FallbackCatalog::FindProductEntry(r->fallbackId));
			}
			// ConsumersOf merges TD luma + TD chroma under the shared "temporal detail" family -> 4 distinct families.
			const std::vector<const ConsumerRow*> readerFamilies = ConsumersOf(kFaceMask);
			Assert::AreEqual(size_t(4), readerFamilies.size(), L"4 families: temporal detail, scaler, sharpening, dither");
			const ConsumerRow* owner = LiveFillOwner(kFaceMask);
			Assert::IsNotNull(owner);
			Assert::AreEqual(std::string("temporal detail"), std::string(owner->family));
		}

		TEST_METHOD(AbsenceIsShownAsFacesNotDetectedWithItsReason)
		{
			const FallbackCatalog::ProductEntry* e = FallbackCatalog::FindProductEntry(FaceMask::kFallbackId);
			Assert::IsNotNull(e);
			const FallbackCatalog::Decision off = FaceMask::StatusDecision(false, nullptr, false, true);
			Assert::IsTrue(off.engaged, L"a reader asked while off: visible");
			Assert::IsTrue(off.reason.find("Faces: not detected (face_detect off)") == 0, FaceWide(off.reason).c_str());
			Assert::IsFalse(FaceMask::StatusDecision(false, nullptr, false, false).engaged, L"off and nobody asked: nothing to show");
			const FallbackCatalog::Decision unreg = FaceMask::StatusDecision(true, nullptr, false, false, "not the catalog's owner unit");
			Assert::IsTrue(unreg.engaged && unreg.reason.find("owner fill not registered") != std::string::npos);
			for (int a = 1; a < int(FaceMask::Absence::Count); ++a)
				Assert::AreNotEqual(std::string("?"), std::string(FaceMask::Token(FaceMask::Absence(a))), L"every absence has a token");
			Assert::AreEqual(std::string("faces: off (face_detect off)"), FaceMask::StatusLine(false, nullptr));
		}
	};

	TEST_CLASS(FaceMaskCpuStageTests)
	{
	public:
		TEST_METHOD(ModelInputIsAreaAveragedStudioLumaPaddedToMultiplesOf32)
		{
			FaceMask::ModelInput m;
			const FaceFixture::Plane flat = FaceFixture::UniformPlane(1920, 1080, 502u);   // 10-bit code 502 = gray 127.5
			Assert::IsTrue(FaceMask::BuildModelInput(flat.View(1), 640, m));
			Assert::AreEqual(640, m.width);
			Assert::AreEqual(384, m.height);
			Assert::AreEqual(360, m.usedHeight);
			const size_t plane = size_t(640) * 384;
			Assert::AreEqual(size_t(3) * plane, m.planes.size());
			Assert::AreEqual(127.5f, m.planes[size_t(100) * 640 + 100], 0.01f);
			Assert::AreEqual(127.5f, m.planes[plane + 5], 0.01f, L"G = B");
			Assert::AreEqual(127.5f, m.planes[2 * plane + 5], 0.01f, L"R = B");
			Assert::AreEqual(0.0f, m.planes[size_t(370) * 640 + 10], L"padding rows are black");
			const FaceFixture::Plane clip = FaceFixture::UniformPlane(64, 64, 1019u);   // above 940 clips to 255
			Assert::IsTrue(FaceMask::BuildModelInput(clip.View(1), 640, m));
			Assert::AreEqual(64, m.width);
			Assert::AreEqual(255.0f, m.planes[0]);
			Assert::IsFalse(FaceMask::BuildModelInput(VpSkeleton::SourceFrameView(), 640, m), L"an invalid view is refused");
		}

		// AUD02-G27: BuildModelInput honours padded strideSamples (excluding 0xFFFFu padding sentinel) across msbShift {8,6,4,0}.
		BEGIN_TEST_METHOD_ATTRIBUTE(BuildModelInputHonorsPaddedStrideAndNonTenBitMsbShifts)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(BuildModelInputHonorsPaddedStrideAndNonTenBitMsbShifts)
		{
			constexpr uint32_t kW = 128, kH = 72, kStride = 160;
			auto buildForShift = [&](uint8_t msbShift, uint32_t viewStride, FaceMask::ModelInput& out) {
				std::vector<uint16_t> buf(size_t(kH) * size_t(kStride), 0xFFFFu);
				for (uint32_t y = 0; y < kH; ++y)
					for (uint32_t x = 0; x < kW; ++x)
					{
						const uint32_t c8 = 24u + ((x + y) % 192u);
						const uint32_t c16 = c8 << 8;
						buf[size_t(y) * size_t(kStride) + size_t(x)] = static_cast<uint16_t>(c16 >> msbShift);
					}
				VpSkeleton::SourceFrameView v;
				v.seq = 1u;
				v.luma = buf.data();
				v.width = kW;
				v.height = kH;
				v.strideSamples = viewStride;
				v.msbShift = msbShift;
				Assert::IsTrue(FaceMask::BuildModelInput(v, 128, out), L"BuildModelInput succeeded");
			};

			FaceMask::ModelInput ref;
			buildForShift(6u, kStride, ref);
			Assert::AreEqual(128, ref.width);
			Assert::AreEqual(72, ref.usedHeight);
			for (uint8_t shift : { uint8_t(8u), uint8_t(4u), uint8_t(0u) })
			{
				FaceMask::ModelInput got;
				buildForShift(shift, kStride, got);
				Assert::AreEqual(ref.planes.size(), got.planes.size());
				for (size_t i = 0; i < ref.planes.size(); ++i)
					Assert::AreEqual(ref.planes[i], got.planes[i], 1e-4f,
						L"padded stride produces identical gray plane across msbShift 8/6/4/0 with zero 0xFFFFu bleed");
			}

			// Negative control: wrong strideSamples == width reads the 0xFFFFu padding sentinel into active rows.
			FaceMask::ModelInput badStride;
			buildForShift(6u, kW, badStride);
			float maxDiff = 0.0f;
			for (size_t i = 0; i < ref.planes.size(); ++i)
				maxDiff = (std::max)(maxDiff, std::fabs(badStride.planes[i] - ref.planes[i]));
			Assert::IsTrue(maxDiff > 100.0f, L"negative control: wrong strideSamples bleeds 0xFFFFu padding sentinel");
		}

		TEST_METHOD(DecodeFollowsTheYuNetLawAndNmsKeepsOneBoxPerFace)
		{
			SyntheticHeads h(640, 384);
			h.Put(1, 10, 20, 0.81f, 1.0f, 0.5f, 0.25f, 1.0f, 1.2f);
			h.Put(1, 10, 21, 0.64f, 1.0f, -0.5f, 0.25f, 1.0f, 1.2f);
			h.Put(2, 2, 3, 0.9f, 0.9f, 0.0f, 0.0f, 0.5f, 0.5f);
			h.Put(0, 1, 1, 0.1f, 0.1f, 0.0f, 0.0f, 0.0f, 0.0f);
			std::vector<FaceMask::Box> boxes;
			FaceMask::DecodeParams p;
			Assert::IsTrue(FaceMask::DecodeYuNet(h.View(), 640, 384, p, boxes));
			Assert::AreEqual(size_t(2), boxes.size());
			Assert::AreEqual(0.9f, boxes[0].score, 1e-5f, L"sorted by score: sqrt(0.81 x 1)");
			const float w = std::exp(1.0f) * 16.0f, hh = std::exp(1.2f) * 16.0f;
			Assert::AreEqual(328.0f - w / 2, boxes[0].x0, 1e-3f);
			Assert::AreEqual(164.0f - hh / 2, boxes[0].y0, 1e-3f);
			Assert::AreEqual(328.0f + w / 2, boxes[0].x1, 1e-3f);
			Assert::AreEqual(164.0f + hh / 2, boxes[0].y1, 1e-3f);
			Assert::AreEqual(0.9f, boxes[1].score, 1e-5f);
			Assert::AreEqual(96.0f, (boxes[1].x0 + boxes[1].x1) / 2, 1e-3f);
			FaceMask::HeadOutputs bad = h.View();
			bad.count[2] = 7;
			Assert::IsFalse(FaceMask::DecodeYuNet(bad, 640, 384, p, boxes));
		}

		TEST_METHOD(CellsAreScoreTimesCoverageAndTheSoftMaskFeathersOutsideTheEllipse)
		{
			FaceMask::Grid g;
			g.width = 160;
			g.height = 96;
			FaceMask::Box b;
			b.x0 = 32;
			b.y0 = 16;
			b.x1 = 72;
			b.y1 = 64;
			b.score = 0.8f;
			std::vector<FaceMask::Box> boxes(1, b);
			std::vector<uint8_t> out;
			FaceMask::Pack(g, boxes, FaceMask::kDetectorRan, out);
			FaceMask::View v;
			v.data = out.data();
			v.bytes = out.size();
			v.grid = g;
			Assert::IsTrue(v.Valid());
			Assert::IsTrue(v.DetectorRan());
			Assert::AreEqual(1, v.FaceCount());
			Assert::AreEqual(72.0f, v.FaceAt(0).x1);
			const uint8_t* c = v.Cells();
			const int cw = g.CellsW();
			Assert::AreEqual(int(std::lround(0.8 * 255)), int(c[1 * cw + 2]), L"fully covered cell = score");
			Assert::AreEqual(int(std::lround(0.4 * 255)), int(c[1 * cw + 4]), L"half covered cell = half");
			Assert::AreEqual(0, int(c[0 * cw + 2]), L"outside the box = 0");
			Assert::AreEqual(0, int(c[1 * cw + 5]));
			const uint8_t* s = v.Soft();
			const int sw = g.SoftW();
			Assert::AreEqual(int(std::lround(0.8 * 255)), int(s[(40 / 4) * sw + (52 / 4)]), L"centre = score");
			Assert::AreEqual(0, int(s[(4 / 4) * sw + (140 / 4)]), L"far away = 0");
			const int tx = (72 + 2) / 4, ty = 40 / 4;
			Assert::IsTrue(s[ty * sw + tx] > 0 && s[ty * sw + tx] < 204, L"feather ramps down outside the ellipse");
			FaceMask::View wrong = v;
			wrong.grid.width = 176;
			Assert::IsFalse(wrong.Valid());
		}

		TEST_METHOD(PackSetsTruncatedFlagAboveMaxFacesEvenWhenCallerFlagsAreZero)
		{
			FaceMask::Grid g;
			g.width = 512;
			g.height = 512;

			// Negative control: exactly kMaxFaces (32) boxes with flags == 0 must NOT set kTruncated.
			std::vector<FaceMask::Box> exact(static_cast<size_t>(FaceMask::kMaxFaces));
			for (size_t i = 0; i < exact.size(); ++i)
			{
				const float x = float((i % 8u) * 64u + 4u);
				const float y = float((i / 8u) * 64u + 4u);
				exact[i] = FaceMask::Box{ x, y, x + 24.0f, y + 24.0f, 0.9f - 0.01f * float(i) };
			}
			std::vector<uint8_t> exactBytes;
			FaceMask::Pack(g, exact, 0u, exactBytes);
			FaceMask::View ev;
			ev.data = exactBytes.data();
			ev.bytes = exactBytes.size();
			ev.grid = g;
			Assert::IsTrue(ev.Valid());
			Assert::AreEqual(FaceMask::kMaxFaces, ev.FaceCount());
			Assert::AreEqual(0, int(ev.Flags() & FaceMask::kTruncated),
				L"negative control: <= kMaxFaces boxes must not set kTruncated");
			Assert::IsTrue((ev.Flags() & FaceMask::kSoftMask) != 0);

			// Over-cap input: 35 (> kMaxFaces = 32) boxes with flags == 0 MUST set kTruncated and cap to kMaxFaces.
			std::vector<FaceMask::Box> over = exact;
			for (int extra = 0; extra < 3; ++extra)
			{
				const float x = float(extra * 64 + 8);
				over.push_back(FaceMask::Box{ x, 320.0f, x + 24.0f, 344.0f, 0.51f });
			}
			std::vector<uint8_t> overBytes;
			FaceMask::Pack(g, over, 0u, overBytes);
			FaceMask::View ov;
			ov.data = overBytes.data();
			ov.bytes = overBytes.size();
			ov.grid = g;
			Assert::IsTrue(ov.Valid());
			Assert::AreEqual(FaceMask::kMaxFaces, ov.FaceCount());
			Assert::IsTrue((ov.Flags() & FaceMask::kTruncated) != 0,
				L"Pack() with > kMaxFaces boxes must set kTruncated even when caller flags == 0");
			Assert::AreEqual(0, int(ov.Flags() & FaceMask::kDetectorRan),
				L"caller flags == 0 leaves kDetectorRan unset while setting kTruncated | kSoftMask");
			// Dropped boxes (32..34 at y=320..344, cell row 20) must NOT mark cells.
			Assert::AreEqual(0, int(ov.Cells()[20 * g.CellsW() + 0]),
				L"boxes beyond kMaxFaces are dropped before cell rasterisation");
		}
	};

	TEST_CLASS(FaceMaskProducerRegressionTests)
	{
	public:
		TEST_METHOD(PendingOpenStatusAndVisibleFailureTelemetryWithoutReaders)
		{
			// 1. Before first open: StatusLine shows "pending open" (never empty "()") and StatusDecision stays released.
			const FaceFixture::TempStubModel badHeadModel(64, 64, FaceFixture::StubKind::MismatchedHeadSize);
			FaceMask::Producer p(CpuModelConfig(badHeadModel.path, 64), false);
			const std::string preOpenLine = FaceMask::StatusLine(true, &p);
			Assert::IsTrue(preOpenLine.find("faces: on (pending open), 0 face(s), 0 ms per run, 0 run / 0 skipped / 0 failed") == 0,
				FaceWide(preOpenLine).c_str());
			Assert::IsFalse(FaceMask::StatusDecision(true, &p, true, false).engaged,
				L"before any failed run or open failure, StatusDecision is released");

			// 2. BadGeometry (16x16 < 32x32) with ZERO Acquire readers: StatusDecision engages and StatusLine shows reason.
			const FaceFixture::Plane tiny = FaceFixture::UniformPlane(16, 16, 400u);
			p.Offer(tiny.View(1));
			Assert::AreEqual(uint64_t(0), p.Stats()->served.load());
			Assert::AreEqual(uint64_t(0), p.Stats()->declined.load(), L"zero Acquire readers");
			const FallbackCatalog::Decision dGeom = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(dGeom.engaged, L"BadGeometry must engage product.face_mask even with 0 Acquire readers");
			Assert::AreEqual(std::string(FaceMask::kFallbackId), dGeom.id);
			Assert::IsTrue(dGeom.reason.find("Faces: not detected (unsupported frame size)") == 0, FaceWide(dGeom.reason).c_str());
			const std::string geomLine = FaceMask::StatusLine(true, &p);
			Assert::IsTrue(geomLine.find("; last run failed (unsupported frame size)") != std::string::npos, FaceWide(geomLine).c_str());

			// 3. NoSource (invalid view) with ZERO Acquire readers: visible in StatusDecision and StatusLine.
			VpSkeleton::SourceFrameView emptyView;
			emptyView.seq = 2;
			p.Offer(emptyView);
			const FallbackCatalog::Decision dNoSrc = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(dNoSrc.engaged);
			Assert::IsTrue(dNoSrc.reason.find("Faces: not detected (no source luma)") == 0, FaceWide(dNoSrc.reason).c_str());
			Assert::IsTrue(FaceMask::StatusLine(true, &p).find("; last run failed (no source luma)") != std::string::npos);

			// 4. InferenceFailed (session opens on CPU EP, Detect() fails on mismatched YuNet head count) with ZERO Acquire readers.
			const FaceFixture::Plane valid64 = FaceFixture::UniformPlane(64, 64, 502u);
			p.Offer(valid64.View(3));
			Assert::IsTrue(p.DetectorState() == FaceMask::Absence::None, L"session opened cleanly on CPU EP");
			Assert::AreEqual(uint64_t(1), p.Stats()->failed.load());
			Assert::AreEqual(uint64_t(0), p.Stats()->declined.load(), L"still zero Acquire readers");
			const FallbackCatalog::Decision dInf = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(dInf.engaged, L"100% inference failure must engage StatusDecision even when unwired (0 readers)");
			Assert::IsTrue(dInf.reason.find("Faces: not detected (detector failed: YuNet head sizes do not match the input)") == 0,
				FaceWide(dInf.reason).c_str());
			const std::string infLine = FaceMask::StatusLine(true, &p);
			Assert::IsTrue(infLine.find("faces: on (cpu), ") == 0, FaceWide(infLine).c_str());
			Assert::IsTrue(infLine.find("0 run / 0 skipped / 1 failed") != std::string::npos, FaceWide(infLine).c_str());
			Assert::IsTrue(infLine.find("; last run failed (detector failed: YuNet head sizes do not match the input)") != std::string::npos,
				FaceWide(infLine).c_str());

			// 5. Positive control + OwnerFill + truncation telemetry on a valid synthetic YuNet-head model.
			const FaceFixture::TempStubModel overMaxModel(128, 128, FaceFixture::StubKind::ValidOverMaxFaces);
			auto okProd = std::make_shared<FaceMask::Producer>(CpuModelConfig(overMaxModel.path, 128), false);
			VpSkeleton::SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu,
				FaceMask::kUnitPath, FaceMask::MakeOwnerFill(okProd)) == VpSkeleton::SkeletonMemo::Registration::Registered);
			const VpSkeleton::AcquireResult early = memo.Acquire(VpSkeleton::kFaceMask, 11u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsFalse(early.Ok());
			Assert::IsTrue(early.cause == VpSkeleton::AcquireCause::ReadbackPending);

			const FaceFixture::Plane valid128 = FaceFixture::UniformPlane(128, 128, 502u);
			okProd->Offer(valid128.View(11));
			Assert::IsFalse(FaceMask::StatusDecision(true, okProd.get(), true, false).engaged,
				L"successful run keeps StatusDecision released");
			Assert::AreEqual(uint64_t(1), okProd->Stats()->ran.load());
			Assert::AreEqual(uint64_t(1), okProd->Stats()->truncated.load());
			const std::string truncLine = FaceMask::StatusLine(true, okProd.get());
			Assert::IsTrue(truncLine.find("1 run(s) over 32 faces (lowest dropped)") != std::string::npos, FaceWide(truncLine).c_str());

			const VpSkeleton::AcquireResult got = memo.Acquire(VpSkeleton::kFaceMask, 11u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(got.Ok());
			FaceMask::View view;
			view.data = got.cpu;
			view.bytes = got.cpuBytes;
			view.grid.width = 128;
			view.grid.height = 128;
			Assert::IsTrue(view.Valid() && view.DetectorRan());
			Assert::AreEqual(FaceMask::kMaxFaces, view.FaceCount());
			Assert::IsTrue((view.Flags() & FaceMask::kTruncated) != 0);
			const VpSkeleton::AcquireResult reused = memo.Acquire(VpSkeleton::kFaceMask, 11u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsTrue(reused.status == VpSkeleton::AcquireStatus::Reused, L"computed once per frame, then reused");
		}

		TEST_METHOD(NonFloatOnnxOutputTensorFailsClosedVisibly)
		{
			const FaceFixture::TempStubModel int32Model(64, 64, FaceFixture::StubKind::NonFloatInt32Heads);
			FaceMask::Detector det;
			Assert::IsTrue(det.Open(CpuModelConfig(int32Model.path, 64)),
				FaceWide("INT32 stub session opens: " + det.LastError()).c_str());

			const FaceFixture::Plane plane = FaceFixture::UniformPlane(64, 64, 502u);
			FaceMask::ModelInput in;
			Assert::IsTrue(FaceMask::BuildModelInput(plane.View(1), 64, in));
			FaceMask::RawHeads raw;
			Assert::IsFalse(det.RunRaw(in, raw), L"non-float output tensor must fail closed before reading buffer as float*");
			Assert::IsTrue(det.State() == FaceMask::Absence::InferenceFailed);
			Assert::IsTrue(det.LastError().find("unexpected YuNet output tensor element type") != std::string::npos,
				FaceWide(det.LastError()).c_str());

			// Producer surfaces the same element-type failure visibly in StatusDecision and StatusLine.
			FaceMask::Producer prod(CpuModelConfig(int32Model.path, 64), false);
			prod.Offer(plane.View(5));
			FaceMask::Producer::Result r;
			Assert::IsTrue(prod.Lookup(5, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::InferenceFailed);
			Assert::AreEqual(uint64_t(1), prod.Stats()->failed.load());
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, &prod, true, false);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(d.reason.find("unexpected YuNet output tensor element type") != std::string::npos,
				FaceWide(d.reason).c_str());
		}

		TEST_METHOD(ProducerResetClearsMonotonicSequenceTrackingAcrossRestart)
		{
			using namespace VpSkeleton;
			const FaceFixture::TempStubModel okModel(128, 128, FaceFixture::StubKind::ValidTwoFaces);
			auto prod = std::make_shared<FaceMask::Producer>(CpuModelConfig(okModel.path, 128), false);
			SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod)) ==
				SkeletonMemo::Registration::Registered);

			const FaceFixture::Plane plane = FaceFixture::UniformPlane(128, 128, 502u);
			prod->Offer(plane.View(100));
			FaceMask::Producer::Result r100;
			Assert::IsTrue(prod->Lookup(100, r100) && r100.absence == FaceMask::Absence::None);

			// Negative control BEFORE Reset(): seq=1 (< latestOffered_=100) is treated as an older missed frame (Absence::NotRun)
			// and latches OwnerDeclined in the memo for that epoch.
			FaceMask::Producer::Result rBefore;
			Assert::IsTrue(prod->Lookup(1, rBefore), L"negative control: before Reset(), seq=1 <= latestOffered_=100 is definite");
			Assert::IsTrue(rBefore.absence == FaceMask::Absence::NotRun);
			const AcquireResult preReset = memo.Acquire(kFaceMask, 1u, AcquireForm::Cpu);
			Assert::IsFalse(preReset.Ok());
			Assert::IsTrue(preReset.cause == AcquireCause::OwnerDeclined);

			// Resync / sequence restart: Reset() + memo epoch bump restores non-latched ReadbackPending for seq=1!
			prod->Reset();
			memo.BumpEpoch(SkeletonMemo::InvalidateCause::Reset);
			FaceMask::Producer::Result rAfter;
			Assert::IsFalse(prod->Lookup(1, rAfter),
				L"after Reset(), Lookup(1) must return false (pending), never stale Absence::NotRun");
			const AcquireResult postResetEarly = memo.Acquire(kFaceMask, 1u, AcquireForm::Cpu);
			Assert::IsFalse(postResetEarly.Ok());
			Assert::IsTrue(postResetEarly.cause == AcquireCause::ReadbackPending,
				L"after Reset(), Acquire(1) must be ReadbackPending (retried, never latched OwnerDeclined)");

			// Offering seq=1 on the restarted timeline now serves the product cleanly.
			prod->Offer(plane.View(1));
			const AcquireResult postResetServed = memo.Acquire(kFaceMask, 1u, AcquireForm::Cpu);
			Assert::IsTrue(postResetServed.Ok(), L"restarted seq=1 serves cleanly once offered");
			FaceMask::View v;
			v.data = postResetServed.cpu;
			v.bytes = postResetServed.cpuBytes;
			v.grid.width = 128;
			v.grid.height = 128;
			Assert::IsTrue(v.Valid() && v.FaceCount() == 2);
		}

		TEST_METHOD(ThreadedProducerExercisesMailboxReplacementAndReportsNotRun)
		{
			const FaceFixture::TempStubModel okModel(640, 384, FaceFixture::StubKind::ValidTwoFaces);
			auto prod = std::make_shared<FaceMask::Producer>(CpuModelConfig(okModel.path, 640), true);
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(1920, 1080, 502u);

			// Offer 64 1080p frames back-to-back (~microseconds total) while the worker opens the ORT session and
			// area-averages 1920x1080 -> 640x360 (~milliseconds per frame), guaranteeing single-slot mailbox replacement.
			constexpr uint64_t kBurst = 64;
			for (uint64_t s = 1; s <= kBurst; ++s)
				prod->Offer(plane.View(s));

			FaceMask::Producer::Result rLast;
			const auto t0 = std::chrono::steady_clock::now();
			while (!prod->Lookup(kBurst, rLast) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(30))
				std::this_thread::sleep_for(std::chrono::milliseconds(10));

			Assert::IsTrue(prod->Lookup(kBurst, rLast) && rLast.absence == FaceMask::Absence::None,
				L"the latest frame in the mailbox runs to completion");
			const uint64_t ran = prod->Stats()->ran.load();
			const uint64_t skipped = prod->Stats()->skipped.load();
			Assert::IsTrue(skipped > 0u, L"non-vacuity: threaded burst must genuinely exercise mailbox skip (NotRun)");
			Assert::IsTrue(ran >= 1u);
			Assert::AreEqual(kBurst, ran + skipped, L"every offered frame is either run or counted as skipped");

			bool sawNotRun = false;
			uint64_t sampleSkippedSeq = 0;
			for (uint64_t s = 1; s < kBurst; ++s)
			{
				FaceMask::Producer::Result rs;
				if (prod->Lookup(s, rs) && rs.absence != FaceMask::Absence::None)
				{
					Assert::IsTrue(rs.absence == FaceMask::Absence::NotRun, L"a skipped frame reports Absence::NotRun");
					sawNotRun = true;
					sampleSkippedSeq = s;
				}
			}
			Assert::IsTrue(sawNotRun, L"at least one skipped frame must report Absence::NotRun via Lookup");

			VpSkeleton::SkeletonMemo memo;
			Assert::IsTrue(memo.RegisterOwnerFill(VpSkeleton::kFaceMask, VpSkeleton::AcquireForm::Cpu,
				FaceMask::kUnitPath, FaceMask::MakeOwnerFill(prod)) == VpSkeleton::SkeletonMemo::Registration::Registered);
			const VpSkeleton::AcquireResult skippedAcq = memo.Acquire(VpSkeleton::kFaceMask, sampleSkippedSeq, VpSkeleton::AcquireForm::Cpu);
			Assert::IsFalse(skippedAcq.Ok());
			Assert::IsTrue(skippedAcq.cause == VpSkeleton::AcquireCause::OwnerDeclined);
			// LS-IN-SIDT3 C12: the exact cause line, not a contains-match. Composition (SkeletonMemo::Fail + the declining fill's reason):
			// "<AcquireCause token>, frame <seq>" then " (<declineReason>)"; the owner fill's reason for Absence::NotRun is
			// "Faces: not detected (<Absence token>)". Fails if: the frame number, the cause token or the NotRun reason changes, or text is
			// prepended / appended to the line (all of which the former find() accepted).
			const std::string expectedCause = "owner fill declined, frame " + std::to_string(sampleSkippedSeq) +
				" (Faces: not detected (detector did not reach this frame))";
			Assert::AreEqual(expectedCause, memo.LastCause(VpSkeleton::kFaceMask), FaceWide(memo.LastCause(VpSkeleton::kFaceMask)).c_str());
			prod->Stop();
		}

		TEST_METHOD(MissingRuntimeAndMissingModelAreVisibleAbsences)
		{
			FaceMask::DetectorConfig noRt = RealYuNetCpuConfig();
			noRt.runtimeDir = FaceFixture::RepoRoot() + L"\\no-such-runtime-dir";
			FaceMask::Producer p(noRt, false);
			const FaceFixture::Plane plane = FaceFixture::UniformPlane(128, 128, 502u);
			p.Offer(plane.View(1));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(1, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::NoRuntime);
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(d.reason.find("Faces: not detected (ONNX Runtime not found") == 0, FaceWide(d.reason).c_str());
			Assert::IsTrue(FaceMask::StatusLine(true, &p).find("faces: not detected (ONNX Runtime not found)") == 0);

			FaceMask::DetectorConfig noModel = RealYuNetCpuConfig();
			noModel.modelPath = FaceFixture::RepoRoot() + L"\\models\\missing-face-model.onnx";
			FaceMask::Producer q(noModel, false);
			q.Offer(plane.View(2));
			Assert::IsTrue(q.Lookup(2, r) && r.absence == FaceMask::Absence::NoModel);
			const FallbackCatalog::Decision dm = FaceMask::StatusDecision(true, &q, true, false);
			Assert::IsTrue(dm.engaged);
			Assert::IsTrue(dm.reason.find("Faces: not detected (face model not found") == 0, FaceWide(dm.reason).c_str());
		}
	};

	TEST_CLASS(FaceMaskDefaultOffAndSkeletonTests)
	{
	public:
		TEST_METHOD(SettingsParseRequiresExplicitAnalysisLaneAndHonoursOriginalPathway)
		{
			const Vpv::Skeleton::Settings none = ParseFaceSkeletonCfg("[vpv]\n");
			Assert::IsFalse(none.faceDetect, L"default off");
			Assert::IsFalse(none.LaneWanted(), L"analysis_lane defaults to off (OD 11-29 A2)");
			Assert::IsFalse(none.FaceWanted());

			const Vpv::Skeleton::Settings faceOnlyLaneDefaultOff = ParseFaceSkeletonCfg("[vpv.skeleton]\nface_detect = on\n");
			Assert::IsTrue(faceOnlyLaneDefaultOff.faceDetect);
			Assert::IsFalse(faceOnlyLaneDefaultOff.LaneWanted(), L"analysis_lane stays off unless explicitly enabled");
			Assert::IsFalse(faceOnlyLaneDefaultOff.FaceWanted(), L"face_detect=on with analysis_lane=off stays inactive");

			const Vpv::Skeleton::Settings onWithLane = ParseFaceSkeletonCfg("[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
			Assert::IsTrue(onWithLane.faceDetect);
			Assert::IsTrue(onWithLane.LaneWanted());
			Assert::IsTrue(onWithLane.FaceWanted(), L"face_detect=on with explicit analysis_lane=on activates FaceWanted()");
			Assert::IsTrue(onWithLane.laneProblems.empty());

			const Vpv::Skeleton::Settings original = ParseFaceSkeletonCfg(
				"[vpv]\npipeline_original_pathway = on\n[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
			Assert::IsFalse(original.FaceWanted(), L"Original pathway forces FaceWanted() off");

			const Vpv::Skeleton::Settings laneOff = ParseFaceSkeletonCfg("[vpv.skeleton]\nanalysis_lane = off\nface_detect = on\n");
			Assert::IsFalse(laneOff.FaceWanted(), L"explicit analysis_lane=off keeps FaceWanted() off");

			const Vpv::Skeleton::Settings bad = ParseFaceSkeletonCfg("[vpv.skeleton]\nanalysis_lane = on\nface_detect = maybe\n");
			Assert::IsFalse(bad.faceDetect, L"invalid value keeps face_detect off");
			Assert::IsFalse(bad.FaceWanted());
			Assert::AreEqual(size_t(1), bad.laneProblems.size(), L"invalid value is reported in laneProblems");
		}

		TEST_METHOD(SkeletonModuleReconcileApplyFaceRefreshAndQueueResetContract)
		{
			using namespace VpSkeleton;

			// (a) Default config: no lane, no "face" tap sink, NoOwnerFill in memo, no "faces:" status line.
			{
				FaceSkeletonHarness h("[vpv]\n");
				h.ApplySettings(0);
				Assert::IsFalse(h.sk.Active(h.Host()));
				Assert::IsFalse(Tap::Registered(h.Host(), FaceMask::kTapSinkName), L"default off registers no face tap sink");
				const Vpv::Skeleton::FrameMemo fm = h.sk.MemoFor(h.Host(), 1u);
				Assert::IsTrue(fm.Valid());
				const AcquireResult r = fm.memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu);
				Assert::IsFalse(r.Ok());
				Assert::IsTrue(r.cause == AcquireCause::NoOwnerFill, L"default off registers no kFaceMask owner fill");
				Assert::IsFalse(HasEngagedFallbackId(h.Status(RE::StatusKind::Fallbacks), FaceMask::kFallbackId));
				Assert::IsFalse(ContainsLinePart(h.Status(RE::StatusKind::Lines), "faces:"));
			}

			// Also verify analysis_lane = on with default face_detect (unset/off): still no face tap sink, NoOwnerFill, no "faces:".
			{
				FaceSkeletonHarness h("[vpv.skeleton]\nanalysis_lane = on\n");
				h.ApplySettings(0);
				Assert::IsTrue(h.sk.Active(h.Host()));
				Assert::IsFalse(Tap::Registered(h.Host(), FaceMask::kTapSinkName));
				const Vpv::Skeleton::FrameMemo fm = h.sk.MemoFor(h.Host(), 1u);
				Assert::IsTrue(fm.Valid());
				Assert::IsTrue(fm.memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu).cause == AcquireCause::NoOwnerFill);
				Assert::IsFalse(ContainsLinePart(h.Status(RE::StatusKind::Lines), "faces:"));
			}

			// (b) face_detect = on with analysis_lane = off -> stays completely OFF.
			{
				FaceSkeletonHarness h("[vpv.skeleton]\nanalysis_lane = off\nface_detect = on\n");
				h.ApplySettings(0);
				Assert::IsFalse(h.sk.Active(h.Host()));
				Assert::IsFalse(Tap::Registered(h.Host(), FaceMask::kTapSinkName));
				const Vpv::Skeleton::FrameMemo fm = h.sk.MemoFor(h.Host(), 1u);
				Assert::IsTrue(fm.Valid());
				Assert::IsTrue(fm.memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu).cause == AcquireCause::NoOwnerFill);
				Assert::IsFalse(ContainsLinePart(h.Status(RE::StatusKind::Lines), "faces:"));
			}

			// (c) face_detect = on + analysis_lane = on + Original pathway (both cfg key via GpuCreated Reconcile(-1) and host originalFlag = 1) -> forced OFF.
			{
				FaceSkeletonHarness hCfgOrig("[vpv]\npipeline_original_pathway = on\n[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
				RE::LifecycleFacts gf;
				gf.host = hCfgOrig.Host();
				gf.kind = RE::Lifecycle::GpuCreated;
				hCfgOrig.sk.OnLifecycle(gf);
				Assert::IsFalse(hCfgOrig.sk.Active(hCfgOrig.Host()));
				Assert::IsFalse(Tap::Registered(hCfgOrig.Host(), FaceMask::kTapSinkName));
				Assert::IsNull(hCfgOrig.sk.MemoOf(hCfgOrig.Host()));
				Assert::IsFalse(ContainsLinePart(hCfgOrig.Status(RE::StatusKind::Lines), "faces:"));

				FaceSkeletonHarness hHostOrig("[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
				hHostOrig.ApplySettings(1);
				Assert::IsFalse(hHostOrig.sk.Active(hHostOrig.Host()));
				Assert::IsFalse(Tap::Registered(hHostOrig.Host(), FaceMask::kTapSinkName));
				Assert::IsNull(hHostOrig.sk.MemoOf(hHostOrig.Host()));
				Assert::IsFalse(ContainsLinePart(hHostOrig.Status(RE::StatusKind::Lines), "faces:"));
			}

			// (d) Live on -> queue restart reset -> live off teardown.
			{
				FaceSkeletonHarness h("[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
				h.ApplySettings(0);
				Assert::IsTrue(h.sk.Active(h.Host()));
				Assert::IsTrue(Tap::Registered(h.Host(), FaceMask::kTapSinkName), L"face_detect=on registers 'face' tap sink");
				VpSkeleton::SkeletonMemo* memo = h.sk.MemoOf(h.Host());
				Assert::IsNotNull(memo);

				// Owner fill is registered; before any frame arrives it reports ReadbackPending (not NoOwnerFill) and "pending open".
				const AcquireResult pendingAcq = memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu);
				Assert::IsFalse(pendingAcq.Ok());
				Assert::IsTrue(pendingAcq.cause == AcquireCause::ReadbackPending);
				h.DriveFrame(0);
				Assert::IsTrue(h.StatusCommand().find("faces: on (pending open)") != std::string::npos);
				Assert::IsFalse(HasEngagedFallbackId(h.Status(RE::StatusKind::Fallbacks), FaceMask::kFallbackId));

				// Deliver seq=100 with 16x16 unsupported geometry (pure CPU short-circuit in Process(), never opens DirectML/GPU!):
				// advances latestOffered_=100 and sets lastRunAbsence=BadGeometry on the worker thread.
				const FaceFixture::Plane tiny16 = FaceFixture::UniformPlane(16, 16, 400u);
				Assert::IsTrue(Tap::Deliver(h.Host(), tiny16.View(100)));
				const auto t0 = std::chrono::steady_clock::now();
				while (memo->Acquire(kFaceMask, 100u, AcquireForm::Cpu).cause == AcquireCause::ReadbackPending &&
				       std::chrono::steady_clock::now() - t0 < std::chrono::seconds(5))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}

				// Negative control BEFORE OnQueue(Reset) (and before sealing seq=100): seq=1 (< latestOffered_=100) declines with OwnerDeclined (NotRun).
				const AcquireResult preReset = memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu);
				Assert::IsFalse(preReset.Ok());
				Assert::IsTrue(preReset.cause == AcquireCause::OwnerDeclined);

				// Drive a render frame so SkeletonModule::Refresh updates status lines even with 0 readers on later frames:
				h.DriveFrame(100);
				Assert::IsTrue(HasEngagedFallbackId(h.Status(RE::StatusKind::Fallbacks), FaceMask::kFallbackId),
					L"Refresh engages product.face_mask when lastRunAbsence != None");
				Assert::IsTrue(h.StatusCommand().find("last run failed (unsupported frame size)") != std::string::npos);

				// Fire SkeletonModule::OnQueue(QueueEvent::Reset): resets face producer monotonic seq tracking + bumps memo epoch!
				RE::QueueFacts qf;
				qf.host = h.Host();
				qf.kind = RE::QueueEvent::Reset;
				qf.seq = 1;
				qf.generation = 2;
				h.sk.OnQueue(qf);
				const AcquireResult postReset = memo->Acquire(kFaceMask, 1u, AcquireForm::Cpu);
				Assert::IsFalse(postReset.Ok());
				Assert::IsTrue(postReset.cause == AcquireCause::ReadbackPending,
					L"after SkeletonModule::OnQueue(Reset), Acquire(1) must return ReadbackPending, not latched NotRun/OwnerDeclined");

				// Also exercise the resync era >= 2 provider reset path: advance to seq=90, then trigger a format/state change era!
				Assert::IsTrue(Tap::Deliver(h.Host(), tiny16.View(90)));
				const auto t1 = std::chrono::steady_clock::now();
				while (memo->Acquire(kFaceMask, 90u, AcquireForm::Cpu).cause == AcquireCause::ReadbackPending &&
				       std::chrono::steady_clock::now() - t1 < std::chrono::seconds(5))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				Assert::IsTrue(memo->Acquire(kFaceMask, 2u, AcquireForm::Cpu).cause == AcquireCause::OwnerDeclined,
					L"negative control before resync era 2: seq=2 <= latestOffered_=90 declines");

				// Grow queue capacity via Flush so VpResync::Shadow builds a brand-new Indicator era (Eras() == 2),
				// firing SkeletonModule's Era > 1 provider callback (fp->Reset() + memo->Clear()).
				RE::QueueFacts growFlush;
				growFlush.host = h.Host();
				growFlush.kind = RE::QueueEvent::Flush;
				growFlush.generation = 3;
				growFlush.frames = 128;
				growFlush.text = "face-era2-test";
				h.resync.OnQueue(growFlush);

				RE::FrameContext resyncFc;
				resyncFc.host = h.Host();
				resyncFc.phase = RE::FramePhase::Begin;
				resyncFc.seq = 2;
				h.resync.OnFrame(resyncFc);
				const AcquireResult postEraReset = memo->Acquire(kFaceMask, 2u, AcquireForm::Cpu);
				Assert::IsFalse(postEraReset.Ok());
				Assert::IsTrue(postEraReset.cause == AcquireCause::ReadbackPending,
					L"after resync era >= 2, Acquire(2) must return ReadbackPending, not latched NotRun/OwnerDeclined");

				// Switch face_detect on -> off while keeping analysis_lane = on: removes tap sink, unregisters owner fill, hides "faces:".
				h.WriteCfg("[vpv.skeleton]\nanalysis_lane = on\nface_detect = off\n");
				h.ApplySettings(0);
				Assert::IsTrue(h.sk.Active(h.Host()), L"analysis_lane remains active");
				Assert::IsFalse(Tap::Registered(h.Host(), FaceMask::kTapSinkName), L"on -> off unregisters 'face' tap sink");
				const AcquireResult afterOff = memo->Acquire(kFaceMask, 2u, AcquireForm::Cpu);
				Assert::IsFalse(afterOff.Ok());
				Assert::IsTrue(afterOff.cause == AcquireCause::NoOwnerFill, L"on -> off unregisters kFaceMask owner fill");
				// Wait for the async reaper triggered by ApplySettings(0) to finish joining the retired producer
				// before asserting "faces:" is gone (while pending > 0, SkeletonModule intentionally shows "Faces: stopping").
				const auto tRetire = std::chrono::steady_clock::now();
				while (FaceMask::RetireStatus().pending != 0 &&
				       std::chrono::steady_clock::now() - tRetire < std::chrono::seconds(2))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(5));
				}
				Assert::AreEqual(size_t(0), FaceMask::RetireStatus().pending, L"async reaper drained within bound");
				h.DriveFrame(3);
				Assert::IsTrue(h.StatusCommand().find("faces:") == std::string::npos);
			}
		}

		TEST_METHOD(SchemaValidationAndVpvSectionFaceDetectWiring)
		{
			// VpvSchemaValidation: [vpv.skeleton] face_detect accepts off/on (case-insensitive) and rejects invalid values.
			for (const char* validVal : { "off", "on", "OFF", "On" })
			{
				ConfigFile cfg;
				Assert::IsTrue(LoadTempConfigFile(std::string("[vpv.skeleton]\nface_detect = ") + validVal + "\n", cfg));
				std::string err;
				Assert::IsTrue(Vpv::Schema::ValidateExtraSections(cfg, err), FaceWide(err).c_str());
				Assert::IsTrue(Vpv::Schema::ValidateVpvConfig(cfg, err), FaceWide(err).c_str());
			}
			for (const char* badVal : { "maybe", "2", "auto" })
			{
				ConfigFile cfg;
				Assert::IsTrue(LoadTempConfigFile(std::string("[vpv.skeleton]\nface_detect = ") + badVal + "\n", cfg));
				std::string err;
				Assert::IsFalse(Vpv::Schema::ValidateExtraSections(cfg, err), L"invalid face_detect must fail ValidateExtraSections");
				Assert::AreEqual(std::string("[vpv.skeleton] invalid face_detect '") + badVal + "'", err);
				err.clear();
				Assert::IsFalse(Vpv::Schema::ValidateVpvConfig(cfg, err), L"invalid face_detect must fail ValidateVpvConfig");
			}

			// LS-IN-SIDT3 C11: the VpvSection.cpp SOURCE GREP was replaced by the model the control drives. The Developer control
			// "expert.face_detect" writes [vpv.skeleton] face_detect = on when checked, REMOVES the key when unchecked, and is greyed on
			// the Original pathway; the dialog itself (checkbox, save, reopen, Original grey reason) is exercised by VpvConfigTests
			// testFaceDetectDeveloperControl (Qt, run_config_tests.ps1). Here: the states that control can leave in the file read back
			// as the settings model says, through the same parser the skeleton uses (Vpv::Skeleton::Parse).
			// Fails if: the parser ignores face_detect = on, treats the removed key as on, reports the key as unknown, or lets the
			// Original pathway produce faces.
			const Vpv::Skeleton::Settings checkedState = ParseFaceSkeletonCfg("[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
			Assert::IsTrue(checkedState.faceDetect, L"checked: face_detect = on reads as on");
			Assert::IsTrue(checkedState.FaceWanted(), L"checked with the lane on: faces are produced");
			Assert::IsTrue(checkedState.laneProblems.empty(), L"face_detect is a known [vpv.skeleton] key (no problem line)");
			const Vpv::Skeleton::Settings uncheckedState = ParseFaceSkeletonCfg("[vpv.skeleton]\nanalysis_lane = on\n");
			Assert::IsFalse(uncheckedState.faceDetect, L"unchecked: the removed key reads as off (default)");
			Assert::IsFalse(uncheckedState.FaceWanted());
			Assert::IsTrue(uncheckedState.laneProblems.empty());
			const Vpv::Skeleton::Settings originalState =
				ParseFaceSkeletonCfg("[vpv]\npipeline_original_pathway = on\n[vpv.skeleton]\nanalysis_lane = on\nface_detect = on\n");
			Assert::IsTrue(originalState.originalPathway, L"fixture: the Original pathway is read");
			Assert::IsFalse(originalState.FaceWanted(), L"Original pathway: no faces whatever the (greyed) control left in the file");
		}

		TEST_METHOD(ReaperStateDestructorDetachesFinishedJoinableThreadWithoutTerminating)
		{
			// Regression proof for DLL-unload std::terminate (0xC0000409):
			// When FaceMask::ReaperLoop exits after draining its queue, rs->thread stays joinable() == true
			// until ShutdownReaper() joins it. If DLL unload destroys the static ReaperState without a
			// prior ShutdownReaper(), ~ReaperState() must detach (never join under loader lock and never
			// let ~std::thread() call std::terminate()).
			std::atomic<bool> finished{ false };
			{
				FaceMask::ReaperState rs;
				rs.thread = std::thread([&finished]() { finished.store(true, std::memory_order_release); });
				const auto t0 = std::chrono::steady_clock::now();
				while (!finished.load(std::memory_order_acquire) &&
				       std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
				{
					std::this_thread::sleep_for(std::chrono::milliseconds(1));
				}
				Assert::IsTrue(finished.load(std::memory_order_acquire), L"worker exited cleanly");
				Assert::IsTrue(rs.thread.joinable(), L"precondition: thread is still joinable on ReaperState destruction");
			}
			// Self-release path: static owner drops its shared_ptr while the worker thread still holds the
			// last reference, so ~ReaperState() executes on rs->thread itself (must detach without deadlock/terminate).
			// Capture atomics via shared_ptr so no stack reference can outlive the test frame after detach.
			auto callerDropped = std::make_shared<std::atomic<bool>>(false);
			auto selfDone = std::make_shared<std::atomic<bool>>(false);
			{
				auto rs = std::make_shared<FaceMask::ReaperState>();
				rs->thread = std::thread([rs, callerDropped, selfDone]() {
					const auto t0 = std::chrono::steady_clock::now();
					while (!callerDropped->load(std::memory_order_acquire) &&
					       std::chrono::steady_clock::now() - t0 < std::chrono::seconds(2))
					{
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					}
					selfDone->store(true, std::memory_order_release);
				});
				rs.reset();
				callerDropped->store(true, std::memory_order_release);
			}
			const auto tSelf = std::chrono::steady_clock::now();
			while (!selfDone->load(std::memory_order_acquire) &&
			       std::chrono::steady_clock::now() - tSelf < std::chrono::seconds(2))
			{
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			}
			Assert::IsTrue(selfDone->load(std::memory_order_acquire), L"self-release path completed without deadlock or terminate");
		}

		// AUD02-G27: FaceMask::ShutdownReaper(1ms) timeout returns false, increments overdue, and engages RetireNote();
		// RAII guard unblocks the fake detector, drains the detached reaper thread, and restores overdue.
		BEGIN_TEST_METHOD_ATTRIBUTE(ShutdownReaperTimeoutIncrementsOverdueAndEngagesRetireNote)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ShutdownReaperTimeoutIncrementsOverdueAndEngagesRetireNote)
		{
			Assert::IsTrue(FaceMask::ShutdownReaper(std::chrono::seconds(5)), L"precondition: reaper drained");
			const uint64_t overdueBefore = FaceMask::Reaper()->overdue.load();

			struct Gate
			{
				std::mutex mu;
				std::condition_variable cv;
				bool released = false;
				std::atomic<bool> openEntered{ false };
				void Unblock()
				{
					{
						std::lock_guard<std::mutex> lk(mu);
						released = true;
					}
					cv.notify_all();
				}
			};
			struct BlockingOpenDetector final : FaceMask::DetectorInterface
			{
				std::shared_ptr<Gate> g;
				explicit BlockingOpenDetector(std::shared_ptr<Gate> gate) : g(std::move(gate)) {}
				bool Open(const FaceMask::DetectorConfig&) override
				{
					g->openEntered.store(true);
					std::unique_lock<std::mutex> lk(g->mu);
					g->cv.wait(lk, [this]() { return g->released; });
					return true;
				}
				bool IsOpen() const override { return true; }
				FaceMask::Absence State() const override { return FaceMask::Absence::None; }
				std::string LastError() const override { return std::string(); }
				std::string DeviceName() const override { return "blocking-open"; }
				bool Detect(const FaceMask::ModelInput&, int, int, std::vector<FaceMask::Box>&, bool* trunc) override
				{
					if (trunc) *trunc = false;
					return true;
				}
				void RequestTerminate() override {}
			};

			auto gate = std::make_shared<Gate>();
			struct ReaperRestoreGuard
			{
				std::shared_ptr<Gate> g;
				uint64_t savedOverdue = 0;
				~ReaperRestoreGuard()
				{
					if (g)
						g->Unblock();
					const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
					while ((FaceMask::RetireStatus().threads != 0 || FaceMask::RetireStatus().pending != 0u)
						&& std::chrono::steady_clock::now() < deadline)
						std::this_thread::sleep_for(std::chrono::milliseconds(1));
					FaceMask::Reaper()->overdue.store(savedOverdue);
				}
			} guard{ gate, overdueBefore };

			FaceMask::DetectorConfig cfg;
			cfg.backend = FaceMask::Backend::Cpu;
			auto prod = std::make_shared<FaceMask::Producer>(cfg, true,
				[gate]() { return std::unique_ptr<FaceMask::DetectorInterface>(new BlockingOpenDetector(gate)); });
			const FaceFixture::Plane p64 = FaceFixture::UniformPlane(64, 64, 502u);
			prod->Offer(p64.View(1));
			const auto enterDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while (!gate->openEntered.load() && std::chrono::steady_clock::now() < enterDeadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::IsTrue(gate->openEntered.load(), L"worker entered blocking Open");

			FaceMask::Retire(std::move(prod));
			Assert::IsFalse(FaceMask::ShutdownReaper(std::chrono::milliseconds(1)),
				L"ShutdownReaper(1ms) times out while detector is blocked in Open");
			Assert::AreEqual(overdueBefore + 1u, FaceMask::RetireStatus().overdue,
				L"timeout increments RetireStatus().overdue");
			const std::string note = FaceMask::RetireNote();
			Assert::IsTrue(note.find("exceeded the bound") != std::string::npos,
				L"RetireNote() surfaces the shutdown timeout");

			gate->Unblock();
			const auto drainDeadline = std::chrono::steady_clock::now() + std::chrono::seconds(5);
			while ((FaceMask::RetireStatus().threads != 0 || FaceMask::RetireStatus().pending != 0u)
				&& std::chrono::steady_clock::now() < drainDeadline)
				std::this_thread::sleep_for(std::chrono::milliseconds(1));
			Assert::AreEqual(0, FaceMask::RetireStatus().threads, L"detached reaper drained to 0 live threads");
			Assert::AreEqual(size_t(0), FaceMask::RetireStatus().pending, L"detached reaper drained to 0 pending");
		}
	};

	TEST_CLASS(FaceMaskModelCorpusTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(CpuReferenceFindsBothFacesOfTheFaceFixtureAndMarksTheirCells)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuReferenceFindsBothFacesOfTheFaceFixtureAndMarksTheirCells)
		{
			std::string missing;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"CpuReferenceFindsBothFacesOfTheFaceFixtureAndMarksTheirCells", FaceFixture::HasModelFile(missing), missing))
				return;

			FaceMask::Producer p(RealYuNetCpuConfig(), false);
			const FaceFixture::Plane plane = FaceFixture::FacePlane1080();
			p.Offer(plane.View(7));
			Assert::IsTrue(p.DetectorState() == FaceMask::Absence::None, FaceWide("detector opens: " + p.DetectorError()).c_str());
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(7, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::None,
				FaceWide(std::string("present: ") + FaceMask::Token(r.absence) + " " + p.DetectorError()).c_str());
			FaceMask::View v;
			v.data = r.bytes.data();
			v.bytes = r.bytes.size();
			v.grid.width = 1920;
			v.grid.height = 1080;
			Assert::IsTrue(v.Valid() && v.DetectorRan());
			Assert::AreEqual(2, v.FaceCount(), L"two faces drawn, two found");
			size_t n = 0;
			const FaceFixture::FaceSpot* spots = FaceFixture::TwoFaces(&n);
			for (size_t i = 0; i < n; ++i)
			{
				bool found = false;
				for (int k = 0; k < v.FaceCount(); ++k)
				{
					const FaceMask::Box b = v.FaceAt(k);
					const double cx = (b.x0 + b.x1) / 2, cy = (b.y0 + b.y1) / 2;
					if (std::fabs(cx - spots[i].cx) < 0.25 * spots[i].s && std::fabs(cy - spots[i].cy) < 0.35 * spots[i].s)
					{
						found = true;
						Assert::IsTrue(b.score > 0.7f, L"a clear face scores high");
					}
				}
				Assert::IsTrue(found, L"each drawn face is found at its place");
				const int cx = int(spots[i].cx) >> FaceMask::kCellShift, cy = int(spots[i].cy) >> FaceMask::kCellShift;
				Assert::IsTrue(v.Cells()[cy * v.grid.CellsW() + cx] >= 178, L"the face's centre cell is confident (>= 0.7)");
			}
			Assert::AreEqual(0, int(v.Cells()[(1000 >> 4) * v.grid.CellsW() + (1800 >> 4)]), L"a background cell is 0");
			Assert::AreEqual(uint64_t(1), p.Stats()->ran.load());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(CpuReferenceFindsNoFaceInTheNoFaceFixtureAndThatIsAValidProduct)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(CpuReferenceFindsNoFaceInTheNoFaceFixtureAndThatIsAValidProduct)
		{
			std::string missing;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"CpuReferenceFindsNoFaceInTheNoFaceFixtureAndThatIsAValidProduct", FaceFixture::HasModelFile(missing), missing))
				return;

			FaceMask::Producer p(RealYuNetCpuConfig(), false);
			const FaceFixture::Plane plane = FaceFixture::NoFacePlane1080();
			p.Offer(plane.View(3));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(3, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::None, L"ran: zero faces is a real answer, not an absence");
			FaceMask::View v;
			v.data = r.bytes.data();
			v.bytes = r.bytes.size();
			v.grid.width = 1920;
			v.grid.height = 1080;
			Assert::IsTrue(v.Valid() && v.DetectorRan());
			Assert::AreEqual(0, v.FaceCount());
			for (size_t i = 0; i < v.grid.Cells(); ++i)
				if (v.Cells()[i] != 0) Assert::Fail(L"no cell is marked");
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(OwnerFillServesPendingAndDeclinesVisiblyOnRealYuNetModel)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(OwnerFillServesPendingAndDeclinesVisiblyOnRealYuNetModel)
		{
			std::string missing;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"OwnerFillServesPendingAndDeclinesVisiblyOnRealYuNetModel", FaceFixture::HasModelFile(missing), missing))
				return;

			using namespace VpSkeleton;
			auto producer = std::make_shared<FaceMask::Producer>(RealYuNetCpuConfig(), false);
			SkeletonMemo m;
			Assert::IsTrue(m.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(producer)) ==
				SkeletonMemo::Registration::Registered, L"the catalog owner registers");
			const AcquireResult early = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsFalse(early.Ok());
			Assert::IsTrue(early.cause == AcquireCause::ReadbackPending, L"pending until the detector reaches the frame");
			const FaceFixture::Plane plane = FaceFixture::FacePlane1080();
			producer->Offer(plane.View(11));
			const AcquireResult got = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsTrue(got.Ok(), L"served after the run (the pending did not latch)");
			FaceMask::View v;
			v.data = got.cpu;
			v.bytes = got.cpuBytes;
			v.grid.width = 1920;
			v.grid.height = 1080;
			Assert::IsTrue(v.Valid() && v.FaceCount() == 2);
			const AcquireResult again = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsTrue(again.status == AcquireStatus::Reused, L"computed once per frame, then reused");
			Assert::AreEqual(uint64_t(1), producer->Stats()->ran.load());
			const AcquireResult old = m.Acquire(kFaceMask, 4u, AcquireForm::Cpu);
			Assert::IsFalse(old.Ok());
			Assert::IsTrue(old.cause == AcquireCause::OwnerDeclined);
			Assert::IsTrue(m.LastCause(kFaceMask).find("Faces: not detected (") != std::string::npos,
				FaceWide(m.LastCause(kFaceMask)).c_str());
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(ThreadedProducerRunsRealYuNetOnItsOwnWorkerAndSkipsAreVisible)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Corpus")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(ThreadedProducerRunsRealYuNetOnItsOwnWorkerAndSkipsAreVisible)
		{
			std::string missing;
			if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Corpus,
				"ThreadedProducerRunsRealYuNetOnItsOwnWorkerAndSkipsAreVisible", FaceFixture::HasModelFile(missing), missing))
				return;

			auto p = std::make_shared<FaceMask::Producer>(RealYuNetCpuConfig(), true);
			const FaceFixture::Plane plane = FaceFixture::NoFacePlane1080();
			constexpr uint64_t kOffered = 16;
			for (uint64_t s = 1; s <= kOffered; ++s)
				p->Offer(plane.View(s));
			FaceMask::Producer::Result r;
			const auto t0 = std::chrono::steady_clock::now();
			while (!p->Lookup(kOffered, r) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			Assert::IsTrue(p->Lookup(kOffered, r) && r.absence == FaceMask::Absence::None, L"the latest frame is run");
			const uint64_t ran = p->Stats()->ran.load(), skipped = p->Stats()->skipped.load();
			Assert::IsTrue(skipped > 0u, L"non-vacuity: threaded YuNet burst genuinely exercises mailbox skips");
			Assert::AreEqual(kOffered, ran + skipped, L"every offered frame is either run or counted as skipped");
			for (uint64_t s = 1; s < kOffered; ++s)
				if (p->Lookup(s, r) && r.absence != FaceMask::Absence::None)
					Assert::IsTrue(r.absence == FaceMask::Absence::NotRun, L"a skipped frame says so");
			p->Stop();
		}
	};
}
