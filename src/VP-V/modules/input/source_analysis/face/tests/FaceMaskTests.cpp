// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// input.source_analysis/face (brief C): the face.mask product contract (id, size rule, lag, class, catalog owner, declared readers,
// absence text), the CPU stages (model input, YuNet decode + NMS, cell / soft rasterisation, payload), the producer on the procedural
// face and no-face fixtures through the ONNX Runtime CPU execution provider (THE reference), the owner fill (served / pending /
// declined with its reason) and default OFF (no key = no product, no cost). CPU only; the DirectML parity is FaceMaskWarpTests.
#include "pch.h"
#include "CppUnitTest.h"
using namespace Microsoft::VisualStudio::CppUnitTestFramework;

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/LaneSpareWork.h>
#include <VP-V/core/ProductCatalog.h>
#include <VP-V/core/Products.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/input/source_analysis/face/FaceMaskFill.h>
#include <VP-V/modules/input/source_analysis/face/tests/FaceFixture.h>

#include <Windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <fstream>
#include <string>
#include <thread>
#include <vector>

namespace VideoProcessorTest
{
	namespace
	{
		FaceMask::DetectorConfig CpuReference()
		{
			FaceMask::DetectorConfig c;
			c.backend = FaceMask::Backend::Cpu;
			c.runtimeDir = FaceFixture::RuntimeDir();
			c.modelPath = FaceFixture::ModelPath();
			return c;
		}

		std::wstring W(const std::string& s) { return std::wstring(s.begin(), s.end()); }

		Vpv::Skeleton::Settings ParseCfg(const std::string& text)
		{
			char dir[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, dir);
			const std::string path = std::string(dir) + "vp-face-test-" + std::to_string(GetCurrentProcessId()) + ".cfg";
			{
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out << text;
			}
			ConfigFile config;
			const bool ok = config.Load(path, ConfigFile::ReadPolicy::Fresh);
			std::remove(path.c_str());
			Assert::IsTrue(ok, L"temporary configuration loads");
			return Vpv::Skeleton::Parse(config);
		}

		// One synthetic head set: every anchor score 0 except the listed ones.
		struct SyntheticHeads {
			std::vector<float> cls[3], obj[3], bbox[3];
			int w, h;
			SyntheticHeads(int mw, int mh) : w(mw), h(mh)
			{
				static const int s[3] = { 8, 16, 32 };
				for (int i = 0; i < 3; ++i)
				{
					const size_t n = size_t(mw / s[i]) * size_t(mh / s[i]);
					cls[i].assign(n, 0.0f); obj[i].assign(n, 0.0f); bbox[i].assign(4 * n, 0.0f);
				}
			}
			void Put(int head, int r, int c, float clsV, float objV, float b0, float b1, float b2, float b3)
			{
				static const int s[3] = { 8, 16, 32 };
				const size_t k = size_t(r) * size_t(w / s[head]) + size_t(c);
				cls[head][k] = clsV; obj[head][k] = objV;
				float* b = &bbox[head][4 * k];
				b[0] = b0; b[1] = b1; b[2] = b2; b[3] = b3;
			}
			FaceMask::HeadOutputs View() const
			{
				FaceMask::HeadOutputs o;
				for (int i = 0; i < 3; ++i) { o.cls[i] = cls[i].data(); o.obj[i] = obj[i].data(); o.bbox[i] = bbox[i].data(); o.count[i] = cls[i].size(); }
				return o;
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
			Assert::AreEqual(38, int(kSkeletonProductEnd));
			Assert::AreEqual(36, int(kCameraFitField), L"the id before it is unchanged");
			Assert::AreEqual(35, int(kP10gGrainLevel));
			Assert::AreEqual(29, int(kSourceGeometry));
			Assert::AreEqual(9, int(kP8CameraLabels), L"P8 is untouched: face.mask is a new product, not a P8 field");
			const Registry reg = SkeletonProducts();
			const char* why = nullptr;
			Assert::IsTrue(reg.Validate(&why), why ? W(why).c_str() : L"registry valid");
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
				Dims dims; dims.width = uint32_t(s[0]); dims.height = uint32_t(s[1]);
				FaceMask::Grid g; g.width = s[0]; g.height = s[1];
				Assert::AreEqual(uint64_t(g.PayloadBytes()), BytesOf(d.size, dims), L"declared size == Pack() size");
			}
			FaceMask::Grid g; g.width = 1920; g.height = 1080;
			Assert::AreEqual(120, g.CellsW()); Assert::AreEqual(68, g.CellsH());
			Assert::AreEqual(480, g.SoftW()); Assert::AreEqual(270, g.SoftH());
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
			const std::vector<const ConsumerRow*> readers = ConsumersOf(kFaceMask);
			Assert::AreEqual(size_t(5), readers.size(), L"TD luma, TD chroma, scaler, sharpening, dither");
			for (const ConsumerRow* r : readers)
			{
				Assert::AreEqual(std::string(FaceMask::kFallbackId), std::string(r->fallbackId));
				Assert::IsNotNull(UnwiredConsumerOf(r->decl.id), (W(r->decl.name) + L": declared only until wired with its own switch").c_str());
				Assert::IsNotNull(FallbackCatalog::FindProductEntry(r->fallbackId));
			}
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
			Assert::IsTrue(off.reason.find("Faces: not detected (face_detect off)") == 0, W(off.reason).c_str());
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
			FaceFixture::Plane flat; flat.width = 1920; flat.height = 1080;
			flat.codes = std::make_shared<std::vector<uint16_t>>(size_t(1920) * 1080, uint16_t(502));   // 10-bit code 502 = gray 127.5
			Assert::IsTrue(FaceMask::BuildModelInput(flat.View(1), 640, m));
			Assert::AreEqual(640, m.width); Assert::AreEqual(384, m.height); Assert::AreEqual(360, m.usedHeight);
			const size_t plane = size_t(640) * 384;
			Assert::AreEqual(size_t(3) * plane, m.planes.size());
			Assert::AreEqual(127.5f, m.planes[size_t(100) * 640 + 100], 0.01f);
			Assert::AreEqual(127.5f, m.planes[plane + 5], 0.01f, L"G = B");
			Assert::AreEqual(127.5f, m.planes[2 * plane + 5], 0.01f, L"R = B");
			Assert::AreEqual(0.0f, m.planes[size_t(370) * 640 + 10], L"padding rows are black");
			FaceFixture::Plane clip; clip.width = 64; clip.height = 64;
			clip.codes = std::make_shared<std::vector<uint16_t>>(size_t(64) * 64, uint16_t(1019));   // above 940 clips to 255
			Assert::IsTrue(FaceMask::BuildModelInput(clip.View(1), 640, m));
			Assert::AreEqual(64, m.width); Assert::AreEqual(255.0f, m.planes[0]);
			Assert::IsFalse(FaceMask::BuildModelInput(VpSkeleton::SourceFrameView(), 640, m), L"an invalid view is refused");
		}

		TEST_METHOD(DecodeFollowsTheYuNetLawAndNmsKeepsOneBoxPerFace)
		{
			SyntheticHeads h(640, 384);
			// stride 16, cell (r 10, c 20): centre ((20 + 0.5) * 16, (10 + 0.25) * 16) = (328, 164), size e^1 * 16 x e^1.2 * 16
			h.Put(1, 10, 20, 0.81f, 1.0f, 0.5f, 0.25f, 1.0f, 1.2f);
			// the same face from the neighbour anchor, lower score: removed by NMS
			h.Put(1, 10, 21, 0.64f, 1.0f, -0.5f, 0.25f, 1.0f, 1.2f);
			// a second face at stride 32, far away
			h.Put(2, 2, 3, 0.9f, 0.9f, 0.0f, 0.0f, 0.5f, 0.5f);
			// below threshold
			h.Put(0, 1, 1, 0.1f, 0.1f, 0.0f, 0.0f, 0.0f, 0.0f);
			std::vector<FaceMask::Box> boxes;
			FaceMask::DecodeParams p;
			Assert::IsTrue(FaceMask::DecodeYuNet(h.View(), 640, 384, p, boxes));
			Assert::AreEqual(size_t(2), boxes.size());
			Assert::AreEqual(0.9f, boxes[0].score, 1e-5f, L"sorted by score: sqrt(0.81 x 1)");
			const float w = std::exp(1.0f) * 16.0f, hh = std::exp(1.2f) * 16.0f;
			Assert::AreEqual(328.0f - w / 2, boxes[0].x0, 1e-3f); Assert::AreEqual(164.0f - hh / 2, boxes[0].y0, 1e-3f);
			Assert::AreEqual(328.0f + w / 2, boxes[0].x1, 1e-3f); Assert::AreEqual(164.0f + hh / 2, boxes[0].y1, 1e-3f);
			Assert::AreEqual(0.9f, boxes[1].score, 1e-5f);
			Assert::AreEqual(96.0f, (boxes[1].x0 + boxes[1].x1) / 2, 1e-3f);
			// a head whose size does not match the input: refused, never decoded against the wrong grid
			FaceMask::HeadOutputs bad = h.View();
			bad.count[2] = 7;
			Assert::IsFalse(FaceMask::DecodeYuNet(bad, 640, 384, p, boxes));
		}

		TEST_METHOD(CellsAreScoreTimesCoverageAndTheSoftMaskFeathersOutsideTheEllipse)
		{
			FaceMask::Grid g; g.width = 160; g.height = 96;
			FaceMask::Box b; b.x0 = 32; b.y0 = 16; b.x1 = 72; b.y1 = 64; b.score = 0.8f;   // cells x 2..4 (x 4 half), y 1..3
			std::vector<FaceMask::Box> boxes(1, b);
			std::vector<uint8_t> out;
			FaceMask::Pack(g, boxes, FaceMask::kDetectorRan, out);
			FaceMask::View v; v.data = out.data(); v.bytes = out.size(); v.grid = g;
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
			// the feather: a texel just past the ellipse edge along x is between 0 and the score
			const int tx = (72 + 2) / 4, ty = 40 / 4;
			Assert::IsTrue(s[ty * sw + tx] > 0 && s[ty * sw + tx] < 204, L"feather ramps down outside the ellipse");
			// a reader with the wrong grid refuses the bytes
			FaceMask::View wrong = v; wrong.grid.width = 176;
			Assert::IsFalse(wrong.Valid());
		}
	};

	TEST_CLASS(FaceMaskProducerCpuTests)
	{
	public:
		TEST_METHOD(CpuReferenceFindsBothFacesOfTheFaceFixtureAndMarksTheirCells)
		{
			FaceMask::Producer p(CpuReference(), false);
			const FaceFixture::Plane plane = FaceFixture::FacePlane1080();
			p.Offer(plane.View(7));
			Assert::IsTrue(p.DetectorState() == FaceMask::Absence::None, W("detector opens: " + p.DetectorError()).c_str());
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(7, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::None, W(std::string("present: ") + FaceMask::Token(r.absence) + " " + p.DetectorError()).c_str());
			FaceMask::View v; v.data = r.bytes.data(); v.bytes = r.bytes.size(); v.grid.width = 1920; v.grid.height = 1080;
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

		TEST_METHOD(CpuReferenceFindsNoFaceInTheNoFaceFixtureAndThatIsAValidProduct)
		{
			FaceMask::Producer p(CpuReference(), false);
			const FaceFixture::Plane plane = FaceFixture::NoFacePlane1080();
			p.Offer(plane.View(3));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(3, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::None, L"ran: zero faces is a real answer, not an absence");
			FaceMask::View v; v.data = r.bytes.data(); v.bytes = r.bytes.size(); v.grid.width = 1920; v.grid.height = 1080;
			Assert::IsTrue(v.Valid() && v.DetectorRan());
			Assert::AreEqual(0, v.FaceCount());
			for (size_t i = 0; i < v.grid.Cells(); ++i)
				if (v.Cells()[i] != 0) Assert::Fail(L"no cell is marked");
		}

		TEST_METHOD(OwnerFillServesPendingAndDeclinesVisibly)
		{
			using namespace VpSkeleton;
			auto producer = std::make_shared<FaceMask::Producer>(CpuReference(), false);
			SkeletonMemo m;
			Assert::IsTrue(m.RegisterOwnerFill(kFaceMask, AcquireForm::Cpu, FaceMask::kUnitPath, FaceMask::MakeOwnerFill(producer)) ==
				SkeletonMemo::Registration::Registered, L"the catalog owner registers");
			// not offered yet: pending, never latched
			const AcquireResult early = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsFalse(early.Ok());
			Assert::IsTrue(early.cause == AcquireCause::ReadbackPending, L"pending until the detector reaches the frame");
			const FaceFixture::Plane plane = FaceFixture::FacePlane1080();
			producer->Offer(plane.View(11));
			const AcquireResult got = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsTrue(got.Ok(), L"served after the run (the pending did not latch)");
			FaceMask::View v; v.data = got.cpu; v.bytes = got.cpuBytes; v.grid.width = 1920; v.grid.height = 1080;
			Assert::IsTrue(v.Valid() && v.FaceCount() == 2);
			const AcquireResult again = m.Acquire(kFaceMask, 11u, AcquireForm::Cpu);
			Assert::IsTrue(again.status == AcquireStatus::Reused, L"computed once per frame, then reused");
			Assert::AreEqual(uint64_t(1), producer->Stats()->ran.load());
			// an older frame that was never offered: declined with its reason
			const AcquireResult old = m.Acquire(kFaceMask, 4u, AcquireForm::Cpu);
			Assert::IsFalse(old.Ok());
			Assert::IsTrue(old.cause == AcquireCause::OwnerDeclined);
			Assert::IsTrue(m.LastCause(kFaceMask).find("Faces: not detected (") != std::string::npos, W(m.LastCause(kFaceMask)).c_str());
		}

		TEST_METHOD(MissingRuntimeIsAVisibleAbsenceNotACrash)
		{
			FaceMask::DetectorConfig c = CpuReference();
			c.runtimeDir = FaceFixture::RepoRoot() + L"\\no-such-dir";
			FaceMask::Producer p(c, false);
			const FaceFixture::Plane plane = FaceFixture::NoFacePlane1080();
			p.Offer(plane.View(1));
			FaceMask::Producer::Result r;
			Assert::IsTrue(p.Lookup(1, r));
			Assert::IsTrue(r.absence == FaceMask::Absence::NoRuntime);
			const FallbackCatalog::Decision d = FaceMask::StatusDecision(true, &p, true, false);
			Assert::IsTrue(d.engaged);
			Assert::IsTrue(d.reason.find("Faces: not detected (ONNX Runtime not found") == 0, W(d.reason).c_str());
			Assert::IsTrue(FaceMask::StatusLine(true, &p).find("faces: not detected (ONNX Runtime not found)") == 0);
			FaceMask::DetectorConfig noModel = CpuReference();
			noModel.modelPath = FaceFixture::RepoRoot() + L"\\models\\missing.onnx";
			FaceMask::Producer q(noModel, false);
			q.Offer(plane.View(2));
			Assert::IsTrue(q.Lookup(2, r) && r.absence == FaceMask::Absence::NoModel);
		}

		TEST_METHOD(ThreadedProducerRunsOnItsOwnWorkerAndSkipsAreVisible)
		{
			auto p = std::make_shared<FaceMask::Producer>(CpuReference(), true);
			const FaceFixture::Plane plane = FaceFixture::NoFacePlane1080();
			for (uint64_t s = 1; s <= 4; ++s)
				p->Offer(plane.View(s));   // faster than the CPU reference: the mailbox keeps the latest
			FaceMask::Producer::Result r;
			const auto t0 = std::chrono::steady_clock::now();
			while (!p->Lookup(4, r) && std::chrono::steady_clock::now() - t0 < std::chrono::seconds(60))
				std::this_thread::sleep_for(std::chrono::milliseconds(20));
			Assert::IsTrue(p->Lookup(4, r) && r.absence == FaceMask::Absence::None, L"the latest frame is run");
			const uint64_t ran = p->Stats()->ran.load(), skipped = p->Stats()->skipped.load();
			Assert::AreEqual(uint64_t(4), ran + skipped, L"every offered frame is either run or counted as skipped");
			for (uint64_t s = 1; s < 4; ++s)
				if (p->Lookup(s, r) && r.absence != FaceMask::Absence::None)
					Assert::IsTrue(r.absence == FaceMask::Absence::NotRun, L"a skipped frame says so");
			p->Stop();
		}
	};

	TEST_CLASS(FaceMaskDefaultOffTests)
	{
	public:
		TEST_METHOD(NoKeyMeansOffAndOffMeansNoOwnerNoProduct)
		{
			const Vpv::Skeleton::Settings none = ParseCfg("[vpv]\n");
			Assert::IsFalse(none.faceDetect, L"default off");
			Assert::IsFalse(none.FaceWanted());
			const Vpv::Skeleton::Settings on = ParseCfg("[vpv.skeleton]\nface_detect = on\n");
			Assert::IsTrue(on.FaceWanted(), L"on with the lane on (its default)");
			Assert::IsTrue(on.laneProblems.empty());
			const Vpv::Skeleton::Settings original = ParseCfg("[vpv]\npipeline_original_pathway = on\n[vpv.skeleton]\nface_detect = on\n");
			Assert::IsFalse(original.FaceWanted(), L"the Original pathway forces off");
			const Vpv::Skeleton::Settings laneOff = ParseCfg("[vpv.skeleton]\nanalysis_lane = off\nface_detect = on\n");
			Assert::IsFalse(laneOff.FaceWanted(), L"no lane, no face product");
			const Vpv::Skeleton::Settings bad = ParseCfg("[vpv.skeleton]\nface_detect = maybe\n");
			Assert::IsFalse(bad.faceDetect, L"an invalid value keeps off");
			Assert::AreEqual(size_t(1), bad.laneProblems.size(), L"and is shown");
			// off = nothing registered: the product is never made (no owner fill, so no detector, thread or cost)
			VpSkeleton::SkeletonMemo m;
			const VpSkeleton::AcquireResult r = m.Acquire(VpSkeleton::kFaceMask, 1u, VpSkeleton::AcquireForm::Cpu);
			Assert::IsFalse(r.Ok());
			Assert::IsTrue(r.cause == VpSkeleton::AcquireCause::NoOwnerFill);
		}
	};
}
