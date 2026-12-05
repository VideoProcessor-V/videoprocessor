// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-CAMERA-ACQUIRE (red tests; spec p3-audit/p-camera-acquire-spec.md B1 / B2): the camera's consumers read P7 and the scene facts
// through the product chain, not through the camera link's private record pool or the frame-analysis store's scene group.
//   * LabelFillReadsTheP7SlotNotThePool: P8 takes the P7 record from the P7 SLOT (EncodeRecordPod bytes -> DecodeRecordPod), as
//     CameraSmoother::PushFromP7Slot does. Fails at 6d216ca55, where CameraLabelFill reads m_link.CausalRecord / FitEntryOf (the pool).
//   * LabelFillAbsentWhenSlotEmpty: negative control: the pool HAS the record, the slot does not: no labels, counted absent (visible).
//   * SceneFactsComeFromTheSceneProduct: SOURCE-LEVEL test. DescribePair / DescribeAhead are file-local functions of
//     CameraExtension.cpp (anonymous namespace) and no public seam at base reaches them without a live engine and a skeleton host, so
//     the test reads the source: the scene facts must come from the scene product (Vpv::Skeleton::SceneGroupOf on the render thread,
//     SceneRecordReader::AcquireScene off it), the frame-analysis store's scene group is not read, the picture rectangle comes from a
//     separate identity-only helper ReadIdentityPicture, and an unknown scene is still counted (st.sceneUnknown).
//   * GuidanceSkipConfirmationReadsTheP7Slot (integrator follow-up, contract item 3): the guidance scheduler confirms a cut skip from the
//     pair's P7 SLOT record (GuidanceScheduler::SetP7Source), not from the pool (m_link.CausalRecord). Fails at 6d216ca55. The same test
//     carries its negative control (a slot fit that saw no cut leaves the skip unconfirmed: the governor trips).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceScheduler.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <map>
#include <cstring>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace VideoProcessorTest
{
	namespace
	{
		// CONTRACT: void CameraLink::CameraLabelFill::SetP7Source(VpSkeleton::LaneLeaseSource source) and
		//           void CameraLink::GuidanceScheduler::SetP7Source(VpSkeleton::LaneLeaseSource source) (integrator follow-up 2026-12-05):
		//   the P7 product's storage (the lease's `bytes` is P7's CpuBuffers ring), set like SetFieldSource sets the fit field's. They do
		//   not exist at 6d216ca55; CameraLinkTest::TrySetP7Source detects them so this file compiles on both sides, and the tests say
		//   when they are missing.
		using CameraLinkTest::TrySetP7Source;

		struct RecordingDevice : CameraLink::ILabelDevice
		{
			int produced = 0;
			uint64_t lastSeq = ~uint64_t(0);
			double lastMarker = 0;
			int lastFieldGridW = 0;
			bool Produce(const CameraModel::CameraMotion& rec, const CameraLink::FieldCopy* field, CameraLink::LabelTarget) override
			{
				++produced;
				lastSeq = rec.seq;
				lastMarker = rec.params.h[2];
				lastFieldGridW = field ? field->gridW : 0;
				return true;
			}
			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x2000 + (t.live ? 0x100 : 0) + t.index));
			}
		};

		// One camera rig: the graph (P7, its fit field, P8), the camera link core attached to it (its pool is filled ONLY by SubmitField)
		// and a label fill over `fillRig` (this rig unless another is given).
		struct Bench
		{
			CameraLinkTest::Rig rig;
			FrameAnalysis::Store store;
			CameraLink::CameraLinkCore core;

			Bench() : core(store)
			{
				CameraLink::CameraLinkSettings s;
				s.p7Wanted = true;
				s.deterministic = true;
				core.OnSettings(s);
				core.SetFieldSources(rig.FieldSource(), VpSkeleton::LaneLeaseSource());
				core.AttachGraph(rig.table.get(), rig.bytes.get(), rig.indicator.get());
				CameraLink::TimingFacts tf;
				tf.measuredSourceHz = 24;
				core.SetTimingFacts(tf);
				core.Producer()->NoteTiming();
			}

			VpSkeleton::LaneLeaseSource P7Source() { return CameraLinkTest::P7SourceOf(rig); }

			// P7(seq) published BY HAND into the slot (the encoded record in the slot's bytes), without the camera worker: the pool stays empty.
			bool PublishP7Slot(uint64_t seq, const CameraModel::CameraMotion& rec) { return CameraLinkTest::PublishP7Record(rig, seq, rec); }

			// The fit field of `seq` published by hand under P7's stamp (as the worker would).
			bool PublishField(uint64_t seq, const CameraLink::FieldCopy& f)
			{
				const VpSkeleton::ReadInfo r = rig.table->Find(VpSkeleton::kP7CameraFit)->Read(seq, true);
				if (!r.header)
					return false;
				std::vector<uint8_t> pod(CameraLink::FitFieldPodBytes(f.Blocks(), f.fwdTrust.size() == f.Blocks()));
				if (CameraLink::EncodeFitFieldPod(f, pod.data(), pod.size()) == 0)
					return false;
				VpSkeleton::SlotSet* pf = rig.table->Find(VpSkeleton::kCameraFitField);
				VpSkeleton::LaneTicket t;
				if (!pf || pf->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) != VpSkeleton::ClaimResult::Claimed)
					return false;
				VpAncestry::Header& h = pf->LaneHeader(t);
				VpSkeleton::LaneInputs pins;
				rig.table->LaneAncestors(VpSkeleton::kCameraFitField, seq, h, pins);
				uint8_t* dst = rig.fieldBytes->Ring(static_cast<size_t>(t.slot));
				std::memset(dst, 0, rig.fieldBytes->Bytes());
				std::memcpy(dst, pod.data(), (std::min)(pod.size(), rig.fieldBytes->Bytes()));
				h.honoured = r.header->honoured;
				const bool ok = pf->Publish(t) == VpSkeleton::PublishResult::Published;
				pins.Unpin();
				return ok;
			}
		};

		const std::vector<VpSkeleton::ProductFrameResult>& SealWith(CameraLinkTest::Rig& rig, CameraLink::CameraLabelFill& fill, uint64_t seq)
		{
			const VpIndicator::Stamp st = rig.indicator->Seal(seq);
			// P7 and its fit field are never live-filled here (no live fit: a frame the worker did not publish stays absent).
			return rig.table->Resolve(seq, st, [&fill](const VpSkeleton::Node& n, uint64_t s, int live, VpAncestry::Header& h, uint32_t) {
				if (n.id == VpSkeleton::kP8CameraLabels)
					return fill.FillLive(s, live, h);
				return n.id != VpSkeleton::kP7CameraFit && n.id != VpSkeleton::kCameraFitField; });
		}

		// A recognisable P7 record for `seq`: a valid similarity fit whose h[2] carries `marker`, with the block grid of `field`.
		CameraModel::CameraMotion MarkedRecord(uint64_t seq, const CameraLink::FieldCopy& field, double marker)
		{
			CameraModel::CameraMotion m;
			m.seq = seq;
			m.pairFrom = seq - 1;
			m.pairTo = seq;
			m.pairSeconds = 1.0 / 24;
			m.valid = true;
			m.reason = CameraModel::Reason::Ok;
			m.params.type = CameraModel::ModelType::Similarity;
			m.params.h[2] = marker;
			m.smoothedParams = m.params;
			m.confidence = 0.9;
			auto blocks = std::make_shared<CameraModel::BlockData>();
			blocks->gridW = field.gridW;
			blocks->gridH = field.gridH;
			blocks->blockSize = field.blockSize;
			blocks->label.assign(field.Blocks(), uint8_t(CameraModel::Label::Camera));
			m.blocks = blocks;
			CameraLinkTest::SetBlockGrid(m, field.gridW, field.gridH, 0);   // CRD3 carries the grid (pinned contract); no-op at base
			return m;
		}

		// ---- source-level scene check (SceneFactsComeFromTheSceneProduct) -------------------------------------------------------------

		// Comments removed (line breaks kept), string literals kept.
		std::string StripComments(const std::string& text)
		{
			std::string out;
			out.reserve(text.size());
			int state = 0;   // 0 code, 1 line comment, 2 block comment, 3 string
			for (size_t i = 0; i < text.size(); ++i)
			{
				const char c = text[i];
				const char next = i + 1 < text.size() ? text[i + 1] : '\0';
				if (state == 0)
				{
					if (c == '/' && next == '/') { state = 1; ++i; }
					else if (c == '/' && next == '*') { state = 2; ++i; }
					else { if (c == '"') state = 3; out += c; }
				}
				else if (state == 1)
				{
					if (c == '\n') { state = 0; out += c; }
				}
				else if (state == 2)
				{
					if (c == '*' && next == '/') { state = 0; ++i; }
					else if (c == '\n') out += c;
				}
				else
				{
					out += c;
					if (c == '\\' && next != '\0') { out += next; ++i; }
					else if (c == '"' || c == '\n') state = 0;
				}
			}
			return out;
		}

		// The body span [open brace, close brace] of the first DEFINITION of function `name` (npos pair when none): a line that starts
		// with a return type (identifiers, ::, <>, *, &) then `name(params) {`. A call inside `if (...) {` is not a definition.
		std::pair<size_t, size_t> BodyOf(const std::string& code, const std::string& name)
		{
			static const std::set<std::string> keywords = { "if", "for", "while", "switch", "return", "sizeof", "catch", "decltype",
				"static_cast", "reinterpret_cast", "const_cast", "dynamic_cast", "alignof", "noexcept" };
			if (keywords.count(name))
				return { std::string::npos, std::string::npos };
			const std::regex def("(^|\\n)[ \\t]*[A-Za-z_][\\w:<>*& \\t]*[ \\t*&]" + name + "\\s*\\(([^;{}]*)\\)\\s*(const\\s*)?\\{");
			std::smatch m;
			if (!std::regex_search(code, m, def))
				return { std::string::npos, std::string::npos };
			const size_t open = static_cast<size_t>(m.position(0) + m.length(0)) - 1;
			int depth = 0;
			for (size_t i = open; i < code.size(); ++i)
			{
				if (code[i] == '{')
					++depth;
				else if (code[i] == '}' && --depth == 0)
					return { open, i };
			}
			return { std::string::npos, std::string::npos };
		}

		std::string Text(const std::string& code, std::pair<size_t, size_t> span)
		{
			return span.first == std::string::npos ? std::string() : code.substr(span.first, span.second - span.first + 1);
		}

		// The body of `name` plus the bodies of the functions it calls that are defined in the same file (one level: a shared helper),
		// except the helper named `skip`.
		std::string BodyWithHelpers(const std::string& code, const std::string& name, const std::string& skip = std::string())
		{
			const std::string body = Text(code, BodyOf(code, name));
			std::string all = body;
			std::set<std::string> seen;
			const std::regex call("\\b([A-Za-z_]\\w*)\\s*\\(");
			for (std::sregex_iterator it(body.begin(), body.end(), call), end; it != end; ++it)
			{
				const std::string callee = (*it)[1].str();
				if (callee == name || callee == skip || !seen.insert(callee).second)
					continue;
				all += "\n" + Text(code, BodyOf(code, callee));
			}
			return all;
		}

		// Every rule of the scene contract the source breaks (empty = compliant). `code` is comment-stripped.
		std::vector<std::wstring> SceneContractViolations(const std::string& code)
		{
			std::vector<std::wstring> bad;
			const std::regex sceneProduct("\\b(SceneGroupOf|AcquireScene)\\s*\\(");
			for (const char* fn : { "DescribePair", "DescribeAhead" })
			{
				const std::wstring wfn(fn, fn + std::strlen(fn));
				if (BodyOf(code, fn).first == std::string::npos)
				{
					bad.push_back(wfn + L" is not defined");
					continue;
				}
				const std::string body = BodyWithHelpers(code, fn);
				if (!std::regex_search(body, sceneProduct))
					bad.push_back(wfn + L" does not take cut / fade from the scene product (SceneGroupOf / AcquireScene)");
				if (body.find("sceneUnknown") == std::string::npos)
					bad.push_back(wfn + L" no longer counts an unknown scene (st.sceneUnknown)");
				// On this path the frame-analysis store is read only through the identity-only picture helper.
				if (std::regex_search(BodyWithHelpers(code, fn, "ReadIdentityPicture"), std::regex("\\bFrameAnalysis::Use::")))
					bad.push_back(wfn + L" reads the frame-analysis store outside ReadIdentityPicture");
			}
			if (std::regex_search(code, std::regex("\\bReadScene\\s*\\(")))
				bad.push_back(L"ReadScene( is still called or defined (the store's scene-group read; also the P4->P7 bypass signature)");
			if (std::regex_search(code, std::regex("\\bFrameAnalysis::kScene\\b")))
				bad.push_back(L"the frame-analysis store's scene group (FrameAnalysis::kScene) is still read");
			if (std::regex_search(code, std::regex("\\.\\s*scene\\s*\\.\\s*(cut|fade)\\b")))
				bad.push_back(L"a record's scene group (<record>.scene.cut / .fade) is still read");
			// The picture rectangle comes from an identity-only helper that is not shaped like a scene read.
			const std::pair<size_t, size_t> pic = BodyOf(code, "ReadIdentityPicture");
			if (pic.first == std::string::npos)
				bad.push_back(L"ReadIdentityPicture (the identity-only picture read) is not defined");
			else
			{
				std::string picBody = Text(code, pic);
				std::string lower = picBody;
				std::transform(lower.begin(), lower.end(), lower.begin(), [](char c) { return static_cast<char>(::tolower(static_cast<unsigned char>(c))); });
				if (picBody.find("kIdentity") == std::string::npos)
					bad.push_back(L"ReadIdentityPicture does not read the identity group");
				if (lower.find("scene") != std::string::npos)
					bad.push_back(L"ReadIdentityPicture names or reads a scene group");
			}
			return bad;
		}

		// A camera link whose pool serves a fitted record per frame (also the on-time record the guide is built from).
		struct PoolLink : CameraLink::ICameraLink
		{
			std::map<uint64_t, std::shared_ptr<const CameraModel::CameraMotion>> records;
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t s) const override { return CausalRecord(s); }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t s) const override
			{
				auto it = records.find(s);
				return it == records.end() ? nullptr : it->second;
			}
			bool FitEntryOf(uint64_t s, std::shared_ptr<const CameraModel::CameraMotion>& out) const override
			{
				out = CausalRecord(s);
				return out != nullptr;
			}
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override { return false; }
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }

			void AddPan(uint64_t seq)
			{
				CameraSynth::Field f(CameraSynth::Grid4K());
				f.FromModel(CameraSynth::PanModel(12, 0));
				f.AddNoise(0.05, 7 + seq);
				CameraModel::Fitter fitter;
				records[seq] = std::make_shared<const CameraModel::CameraMotion>(fitter.Fit(f.Input(1.0 / 24, seq)));
			}
		};

		std::wstring Join(const std::vector<std::wstring>& v)
		{
			std::wstring s;
			for (const std::wstring& x : v)
				s += x + L"; ";
			return s;
		}
	}

	TEST_CLASS(CameraAcquireReadTests)
	{
	public:
		// RED (fails at 6d216ca55): P7(1) is published into its SLOT only (the record encoded in the slot bytes, the fit field under P7's
		// stamp); the camera link's pool is EMPTY for 1 (no field was ever submitted to the worker). The label fill must find the record
		// in the slot, produce labels from it (the device sees the slot's marked record) and serve them.
		TEST_METHOD(LabelFillReadsTheP7SlotNotThePool)
		{
			Bench b;
			RecordingDevice device;
			CameraLink::CameraLabelFill fill(*b.rig.table, *b.core.Link(), device, b.rig.indicator.get());
			fill.SetFieldSource(b.rig.FieldSource());
			const bool seam = TrySetP7Source(fill, b.P7Source(), 0);
			const std::shared_ptr<const CameraLink::FieldCopy> field = CameraLinkTest::PanJob(1, 8).field;
			const double marker = 37.625;
			Assert::IsTrue(b.PublishP7Slot(1, MarkedRecord(1, *field, marker)), L"premise: P7(1) published into the slot by hand");
			Assert::IsTrue(b.PublishField(1, *field), L"premise: the fit field of 1 published under P7's stamp");
			Assert::IsTrue(b.rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) == VpSkeleton::SlotState::Published);
			const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam CameraLabelFill::SetP7Source(LaneLeaseSource) not present]";

			fill.GapWork()->RunChunk(1000);
			Assert::AreEqual(1, device.produced, (L"labels produced from the P7 slot record (the pool is empty)" + seamNote).c_str());
			Assert::AreEqual(uint64_t(1), device.lastSeq, L"the record of frame 1");
			Assert::AreEqual(marker, device.lastMarker, L"the device got the slot's record (its marked h[2])");
			Assert::AreEqual(field->gridW, device.lastFieldGridW, L"and the fit field from its product slot");

			const auto& res = SealWith(b.rig, fill, 1);
			bool p8Sealed = false;
			for (const VpSkeleton::ProductFrameResult& r : res)
				p8Sealed = p8Sealed || (r.id == VpSkeleton::kP8CameraLabels && r.final == VpSkeleton::SealOutcome::Sealed);
			Assert::IsTrue(p8Sealed, L"the lane's P8 is sealed");
			const uint64_t absentBefore = fill.Counters().absent.load();
			CameraLink::CameraLabelsView v;
			Assert::IsTrue(fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v), L"labels served without a pool record");
			Assert::IsTrue(v.available && v.tex != nullptr);
			Assert::AreEqual(field->gridW, v.gridW, L"the label grid (from the slot-side record / fit field header)");
			Assert::AreEqual(field->gridH, v.gridH);
			Assert::AreEqual(absentBefore, fill.Counters().absent.load(), L"nothing counted absent");
		}

		// Negative control (passes at base and after): the camera link's pool HAS the record of frame 1 (the worker fitted it into another
		// graph), the label fill's P7 slot for 1 is EMPTY. No labels are produced and the answer is counted absent (+1, visible).
		TEST_METHOD(LabelFillAbsentWhenSlotEmpty)
		{
			Bench a;   // the core whose pool gets the record
			CameraLink::FramePhaseFacts f;
			f.seq = 1;
			a.rig.PublishInputs(1);
			Assert::IsTrue(a.core.SubmitField(CameraLinkTest::PanJob(1, 8).field, f), L"premise: the field is accepted");
			a.core.ProcessPending();
			Assert::IsTrue(a.rig.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) == VpSkeleton::SlotState::Published,
				L"premise: the worker fitted frame 1 (its pool entry and its own graph's slot exist)");

			CameraLinkTest::Rig other;   // the label fill's graph: P7(1) never published here
			RecordingDevice device;
			CameraLink::CameraLabelFill fill(*other.table, *a.core.Link(), device, other.indicator.get());
			fill.SetFieldSource(other.FieldSource());
			TrySetP7Source(fill, CameraLinkTest::P7SourceOf(other), 0);
			other.PublishInputs(1);
			Assert::IsTrue(other.table->Find(VpSkeleton::kP7CameraFit)->StateOf(1) != VpSkeleton::SlotState::Published,
				L"premise: the fill's P7 slot for 1 is empty");

			fill.GapWork()->RunChunk(1000);
			SealWith(other, fill, 1);
			Assert::AreEqual(0, device.produced, L"no labels from the pool's record");
			const uint64_t absentBefore = fill.Counters().absent.load();
			CameraLink::CameraLabelsView v;
			Assert::IsFalse(fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v));
			Assert::IsFalse(v.available);
			Assert::AreEqual(absentBefore + 1, fill.Counters().absent.load(), L"the miss is counted absent (camera labels status line)");
			Assert::AreEqual(uint64_t(0), fill.Counters().served.load());
		}

		// RED (fails at 6d216ca55), SOURCE-LEVEL (see the file header: DescribePair / DescribeAhead have no test seam): P7's pair facts take
		// cut / fade from the scene product, never from the frame-analysis store's scene group. With a skeleton answering cut = true while
		// the store's scene group says cut = false, only the scene product's answer can reach the facts once the store's scene read is gone.
		TEST_METHOD(SceneFactsComeFromTheSceneProduct)
		{
			const std::string path = SettingsTestSupport::RepoRoot() + "src\\VP-V\\modules\\motion\\estimation\\global_model\\link\\CameraExtension.cpp";
			const std::string raw = SettingsTestSupport::ReadFile(path);
			Assert::IsFalse(raw.empty(), L"CameraExtension.cpp not found");
			const std::vector<std::wstring> bad = SceneContractViolations(StripComments(raw));
			Assert::IsTrue(bad.empty(), (L"CameraExtension.cpp: " + Join(bad)).c_str());

			// Negative control 1: the base shape (the store read in ReadScene, its scene group copied into the facts) is caught.
			const std::string baseShape =
				"SceneRead ReadScene(FrameAnalysis::Store* store, uint64_t seq, bool& have, bool& cut, bool& fade, CameraModel::Rect* picture)\n"
				"{\n"
				"    FrameAnalysis::Record rec;\n"
				"    const FrameAnalysis::ReadStatus status = store->Read(seq, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec);\n"
				"    if ((rec.valid & FrameAnalysis::kScene) != 0) { have = true; cut = rec.scene.cut; fade = rec.scene.fade; }\n"
				"    return SceneRead::Present;\n"
				"}\n"
				"bool DescribePair(CameraHostState& st, FrameAnalysis::Store* store, const FieldCopy& f, PairDescription& d)\n"
				"{\n"
				"    bool have = false, cut = false, fade = false;\n"
				"    ReadScene(store, f.pairTo, have, cut, fade, &d.facts.picture);\n"
				"    if (!have) st.sceneUnknown.fetch_add(1);\n"
				"    return true;\n"
				"}\n"
				"bool DescribeAhead(CameraHostState& st, FrameAnalysis::Store* store, const FieldCopy& f, PairDescription& d)\n"
				"{\n"
				"    bool have = false, cut = false, fade = false;\n"
				"    ReadScene(store, f.pairTo, have, cut, fade, &d.facts.picture);\n"
				"    if (!have) st.sceneUnknown.fetch_add(1);\n"
				"    return true;\n"
				"}\n";
			Assert::IsFalse(SceneContractViolations(baseShape).empty(), L"control: the base shape breaks the contract");

			// Negative control 2: the contract shape passes (the checker is not a blanket failure), and dropping the unknown count fails it.
			const std::string contractShape =
				"bool ReadIdentityPicture(FrameAnalysis::Store* store, uint64_t seq, CameraModel::Rect& picture)\n"
				"{\n"
				"    FrameAnalysis::Record rec;\n"
				"    if (store->Read(seq, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec) != FrameAnalysis::ReadStatus::Ok) return false;\n"
				"    picture.left = rec.id.picture.left;\n"
				"    return true;\n"
				"}\n"
				"bool SceneFacts(CameraHostState& st, uint64_t seq, PairFacts& facts)\n"
				"{\n"
				"    ::FrameAnalysis::Scene scene;\n"
				"    const char* why = nullptr;\n"
				"    if (!Vpv::Skeleton::SceneGroupOf(st.host, seq, scene, &why)) { st.sceneUnknown.fetch_add(1); return false; }\n"
				"    facts.cut = scene.cut;\n"
				"    facts.fade = scene.fade;\n"
				"    return true;\n"
				"}\n"
				"bool DescribePair(CameraHostState& st, FrameAnalysis::Store* store, const FieldCopy& f, PairDescription& d)\n"
				"{\n"
				"    ReadIdentityPicture(store, f.pairTo, d.facts.picture);\n"
				"    SceneFacts(st, f.pairTo, d.facts);\n"
				"    return true;\n"
				"}\n"
				"bool DescribeAhead(CameraHostState& st, FrameAnalysis::Store* store, const FieldCopy& f, PairDescription& d)\n"
				"{\n"
				"    ReadIdentityPicture(store, f.pairTo, d.facts.picture);\n"
				"    SceneFacts(st, f.pairTo, d.facts);\n"
				"    return true;\n"
				"}\n";
			const std::vector<std::wstring> contractBad = SceneContractViolations(contractShape);
			Assert::IsTrue(contractBad.empty(), (L"control: the contract shape passes: " + Join(contractBad)).c_str());
			std::string uncounted = contractShape;
			const std::string count = " st.sceneUnknown.fetch_add(1);";
			uncounted.erase(uncounted.find(count), count.size());
			Assert::IsFalse(SceneContractViolations(uncounted).empty(), L"control: an unknown scene that is no longer counted fails");
		}

		// RED (fails at 6d216ca55) + negative control: a cut-skipped pair is confirmed when the pair's OWN fit saw the cut. That fit is
		// read from the P7 slot of the pair. The pool (and the on-time record the guide is built from) holds a fit with Reason::Ok; the
		// slot holds the same fit with Reason::Cut (confirmed: no trip) or Reason::Ok (control: unconfirmed, the governor trips).
		TEST_METHOD(GuidanceSkipConfirmationReadsTheP7Slot)
		{
			for (const bool slotSawCut : { true, false })
			{
				PoolLink link;
				link.AddPan(1);
				Assert::IsTrue(link.records[1]->valid && link.records[1]->reason == CameraModel::Reason::Ok, L"premise: the pool's fit is usable");
				CameraLinkTest::Rig rig;
				CameraModel::CameraMotion slotRec = *link.records[1];
				slotRec.reason = slotSawCut ? CameraModel::Reason::Cut : CameraModel::Reason::Ok;
				Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 1, slotRec), L"premise: P7(1) published into the slot");
				CameraLink::GuidanceSettings s;
				s.switches.modelGlobal = true;
				s.switches.cutSkip = true;
				CameraLink::GuidanceScheduler sched(link, s);
				const bool seam = TrySetP7Source(sched, CameraLinkTest::P7SourceOf(rig), 0);
				sched.SetContextProvider([](uint64_t, CameraLink::PairContext& c) {
					c.cut = true;
					c.nextPairSeconds = 1.0 / 24;
					return true;
				});
				const CameraLink::GuideResult g = sched.Guide(1, 1.0 / 24);
				Assert::IsTrue(g.frame != nullptr && g.frame->skipMatcher, L"premise: the cut flag skips the matcher on a guided pair");
				const float ok[4] = { 1e9f, 1e9f, -1.0f, -1.0f };   // no escalation: only the skip can trip
				sched.OnCounts(1, ok, 1.0 / 24);
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam GuidanceScheduler::SetP7Source(LaneLeaseSource) not present]";
				if (slotSawCut)
					Assert::IsFalse(sched.Governor().Tripped(), (L"the slot's fit saw the cut: the skip is confirmed (no trip)" + seamNote).c_str());
				else
					Assert::IsTrue(sched.Governor().Tripped(), L"control: the slot's fit saw no cut: the skip is unconfirmed (trip)");
			}
		}
	};
}
