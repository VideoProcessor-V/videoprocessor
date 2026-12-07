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
// P-CAMERA-ACQUIRE Addendum 2 (red at blue 27856214d + red 064d540c4; spec p3-audit/p-camera-acquire-spec.md "Addendum 2"): the P7 slot
// record is CRD4 (the record's `blocks` and an on-time block), so P8 and the guide need no pool read at all.
//   * LabelFillNeedsNoPoolRecord: the fake link's FitEntryOf / CausalRecord give nothing; the CRD4 slot record feeds the device its blocks
//     (Upload and Compute). Control: a CRD3 slot record (no blocks) gives nothing and is counted, although the pool has the record.
//   * ReadP7SlotFillsTheFactsFromTheSlot / OnTimeVerdictOfSlotMatchesTheLinkRule: the one on-time rule over the slot facts, as a table
//     whose bars are the rule documented for CameraLinkCore::OnTimeRecord (CameraLink.h OnTimeMiss / OnTimeRecord).
//   * GuideReadsOnTimeFromTheP7Slot: the guide (and the lane job's "wanted") follow the slot's on-time bit, not the link's OnTimeRecord.
//   * LaneResultReusedOnlyForTheSameSlotRecord: a lane result is reused for the same slot record and refused once the slot holds another
//     record for the same frame (the P7RecordId key), with the identical-record control.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include "CameraLinkTestSupport.h"
#include <VP-V/modules/motion/estimation/global_model/link/CameraFitFieldPod.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelFill.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelPack.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLabelProducer.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraLinkCore.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraRecordPool.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceContext.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuidanceScheduler.h>
#include <VP-V/modules/motion/estimation/global_model/link/GuideLaneJob.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <map>
#include <cstring>
#include <memory>
#include <regex>
#include <set>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// CONTRACT (Addendum 2, pinned): struct CameraLink::P7SlotRead { bool present, sealedAccepted, rejected, stampHonoured;
// CameraModel::CameraMotion rec; }. Declared here so this file names it at the base too, where it is never defined (the probes below
// then report the seam missing). At the package tip it is complete through GuidanceContext.h (its provider reads the slot).
namespace CameraLink
{
	struct P7SlotRead;
}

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
		// The fit field of `seq` published by hand into rig `r`'s field product, under P7(seq)'s honoured stamp (as the worker would).
		bool PublishFieldUnderP7(CameraLinkTest::Rig& r, uint64_t seq, const CameraLink::FieldCopy& f)
		{
			const VpSkeleton::ReadInfo info = r.table->Find(VpSkeleton::kP7CameraFit)->Read(seq, true);
			if (!info.header || !r.fieldBytes)
				return false;
			std::vector<uint8_t> pod(CameraLink::FitFieldPodBytes(f.Blocks(), f.fwdTrust.size() == f.Blocks()));
			if (CameraLink::EncodeFitFieldPod(f, pod.data(), pod.size()) == 0)
				return false;
			VpSkeleton::SlotSet* pf = r.table->Find(VpSkeleton::kCameraFitField);
			VpSkeleton::LaneTicket t;
			if (!pf || pf->Claim(seq, VpAncestry::Provenance::AheadLane, ~uint64_t(0), &t) != VpSkeleton::ClaimResult::Claimed)
				return false;
			VpAncestry::Header& h = pf->LaneHeader(t);
			VpSkeleton::LaneInputs pins;
			r.table->LaneAncestors(VpSkeleton::kCameraFitField, seq, h, pins);
			uint8_t* dst = r.fieldBytes->Ring(static_cast<size_t>(t.slot));
			std::memset(dst, 0, r.fieldBytes->Bytes());
			std::memcpy(dst, pod.data(), (std::min)(pod.size(), r.fieldBytes->Bytes()));
			h.honoured = info.header->honoured;
			const bool ok = pf->Publish(t) == VpSkeleton::PublishResult::Published;
			pins.Unpin();
			return ok;
		}

		struct Bench
		{
			// Addendum 2: the graph is sized for the synthetic fields' picture (the worker's records carry their 240 x 135 blocks).
			CameraLinkTest::Rig rig{ 2, CameraLinkTest::SynthDims() };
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
			bool PublishField(uint64_t seq, const CameraLink::FieldCopy& f) { return PublishFieldUnderP7(rig, seq, f); }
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

		// ---- Addendum 2 seams (pinned contract), detected so this file compiles at the base ---------------------------------------------

		template <class T, class = void>
		struct IsComplete : std::false_type {};
		template <class T>
		struct IsComplete<T, decltype(void(sizeof(T)))> : std::true_type {};

		// The four slot facts and the record of CameraLink::P7SlotRead, in a type this file owns.
		struct SlotFacts
		{
			bool present = false, sealedAccepted = false, rejected = false, stampHonoured = false;
			CameraModel::CameraMotion rec;
		};

		namespace SlotProbe
		{
			using namespace ::CameraLink;
			// CONTRACT: CameraLink::OnTimeMiss CameraLink::OnTimeVerdictOfSlot(const P7SlotRead&, uint64_t seq, OnTimeCheck,
			//           uint64_t p2EpochNow, bool haveP2EpochNow). False = not there (the base).
			template <class R, typename std::enable_if<IsComplete<R>::value, int>::type = 0>
			auto Verdict(const SlotFacts& f, uint64_t seq, OnTimeCheck c, uint64_t p2Now, bool haveP2Now, OnTimeMiss& out, int)
				-> decltype(OnTimeVerdictOfSlot(std::declval<const R&>(), seq, c, p2Now, haveP2Now), bool())
			{
				R r;
				r.present = f.present;
				r.sealedAccepted = f.sealedAccepted;
				r.rejected = f.rejected;
				r.stampHonoured = f.stampHonoured;
				r.rec = f.rec;
				out = OnTimeVerdictOfSlot(r, seq, c, p2Now, haveP2Now);
				return true;
			}
			template <class R>
			bool Verdict(const SlotFacts&, uint64_t, OnTimeCheck, uint64_t, bool, OnTimeMiss&, long) { return false; }

			// CONTRACT: bool CameraLink::ReadP7Slot(const VpSkeleton::LaneLease&, uint64_t seq, P7SlotRead& out). False = not there.
			template <class R, typename std::enable_if<IsComplete<R>::value, int>::type = 0>
			auto Read(const VpSkeleton::LaneLease& lease, uint64_t seq, SlotFacts& out, bool& result, int)
				-> decltype(ReadP7Slot(lease, seq, std::declval<R&>()), bool())
			{
				R r;
				result = ReadP7Slot(lease, seq, r);
				out.present = r.present;
				out.sealedAccepted = r.sealedAccepted;
				out.rejected = r.rejected;
				out.stampHonoured = r.stampHonoured;
				out.rec = r.rec;
				return true;
			}
			template <class R>
			bool Read(const VpSkeleton::LaneLease&, uint64_t, SlotFacts&, bool&, long) { return false; }
		}

		bool VerdictOfSlot(const SlotFacts& f, uint64_t seq, CameraLink::OnTimeCheck c, uint64_t p2Now, bool haveP2Now, CameraLink::OnTimeMiss& out)
		{
			return SlotProbe::Verdict<CameraLink::P7SlotRead>(f, seq, c, p2Now, haveP2Now, out, 0);
		}

		bool ReadSlot(const VpSkeleton::LaneLease& lease, uint64_t seq, SlotFacts& out, bool& result)
		{
			return SlotProbe::Read<CameraLink::P7SlotRead>(lease, seq, out, result, 0);
		}

		// THE ON-TIME RULE, as documented for CameraLinkCore::OnTimeRecord (CameraLink.h: OnTimeMiss causes, OnTimeRecord's "published
		// on time into the on-time target, an AHEAD field, and with check == Full also the P2 epoch, the stamp honoured at the publish and
		// the seal verdict") and pinned by Addendum 2 design 4 in this order: not present -> NotPublished; origin not Ahead ->
		// NoAheadPair; on-time bit clear -> Bridged; PublishOnly stops there (None); Full adds Stale when the seal rejected it, the P2
		// epoch moved, or the stamp is not honoured. The seal's acceptance is not a condition (the matcher of N runs before N's seal).
		CameraLink::OnTimeMiss DocumentedRule(const SlotFacts& f, bool originAhead, bool onTime, CameraLink::OnTimeCheck c,
			uint64_t p2Now, bool haveP2Now, uint64_t p2AtFit)
		{
			using CameraLink::OnTimeMiss;
			if (!f.present)
				return OnTimeMiss::NotPublished;
			if (!originAhead)
				return OnTimeMiss::NoAheadPair;
			if (!onTime)
				return OnTimeMiss::Bridged;
			if (c == CameraLink::OnTimeCheck::PublishOnly)
				return OnTimeMiss::None;
			if (f.rejected || (haveP2Now && p2Now != p2AtFit) || !f.stampHonoured)
				return OnTimeMiss::Stale;
			return OnTimeMiss::None;
		}

		const wchar_t* MissName(CameraLink::OnTimeMiss m)
		{
			switch (m)
			{
			case CameraLink::OnTimeMiss::None: return L"None";
			case CameraLink::OnTimeMiss::NoAheadPair: return L"NoAheadPair";
			case CameraLink::OnTimeMiss::NotPublished: return L"NotPublished";
			case CameraLink::OnTimeMiss::Bridged: return L"Bridged";
			case CameraLink::OnTimeMiss::Stale: return L"Stale";
			case CameraLink::OnTimeMiss::NotThePair: return L"NotThePair";
			default: return L"?";
			}
		}

		// A link whose pool has nothing (FitEntryOf / CausalRecord / SealedRecord / the default OnTimeRecord give no record) unless `pool`
		// is set, then that record for every frame.
		struct NullPoolLink : CameraLink::ICameraLink
		{
			std::shared_ptr<const CameraModel::CameraMotion> pool;
			std::shared_ptr<const CameraModel::CameraMotion> SealedRecord(uint64_t) const override { return pool; }
			std::shared_ptr<const CameraModel::CameraMotion> CausalRecord(uint64_t) const override { return pool; }
			bool FitEntryOf(uint64_t, std::shared_ptr<const CameraModel::CameraMotion>& out) const override
			{
				out = pool;
				return out != nullptr;
			}
			bool LabelsFor(uint64_t, CameraLink::CameraConsumer, CameraLink::CameraLabelsView&) override { return false; }
			std::shared_ptr<const CameraModel::GuidanceFrame> GuideFor(uint64_t) override { return nullptr; }
		};

		// The two label devices of CameraLabelProducer, reduced to their CPU reads of the record (CameraLabelProducer.h):
		//   Upload   packs the CPU labels (CameraLabelPack.h PackLabelTexels: gridW/H, label, modelX/Y, resX/Y, tinyMover);
		//   Compute  prepares the label pass input (PrepareComputePairInput: gridW/H, blockSize, excluded) and reads the thresholds.
		// It keeps a copy of the blocks it was given, so a test compares them with the published ones.
		struct ModeDevice : CameraLink::ILabelDevice
		{
			bool compute = false;
			int calls = 0, produced = 0;
			CameraModel::BlockData got;
			std::vector<float> texels;
			bool Produce(const CameraModel::CameraMotion& rec, const CameraLink::FieldCopy* field, CameraLink::LabelTarget) override
			{
				++calls;
				if (!rec.blocks)
					return false;
				bool ok = false;
				if (compute)
				{
					CameraModel::PairInput in;
					std::vector<float> rx, ry, rt;
					ok = field && CameraLink::PrepareComputePairInput(*field, *rec.blocks, rec.picture, in, rx, ry, rt);
				}
				else
					ok = CameraLink::PackLabelTexels(*rec.blocks, texels);
				if (!ok)
					return false;
				got = *rec.blocks;
				++produced;
				return true;
			}
			pl_tex TextureOf(CameraLink::LabelTarget t) const override
			{
				return reinterpret_cast<pl_tex>(static_cast<uintptr_t>(0x3000 + (t.live ? 0x100 : 0) + t.index));
			}
		};

		// A valid record for `seq` on the grid of `field`. Upload (compute false): the eight per-block arrays, every value distinct;
		// Compute: a labelsOnGpu record, `excluded` and the thresholds only (CameraMotion.h: the GPU pass computes the rest).
		CameraModel::CameraMotion BlockRecord(uint64_t seq, const CameraLink::FieldCopy& field, bool compute)
		{
			CameraModel::CameraMotion m = MarkedRecord(seq, field, 21.5);
			auto b = std::make_shared<CameraModel::BlockData>();
			b->gridW = field.gridW;
			b->gridH = field.gridH;
			b->blockSize = field.blockSize;
			b->absThresholdPx = 0.75f;
			b->relThreshold = 0.125f;
			const size_t n = field.Blocks();
			b->excluded.assign(n, 0);
			for (size_t i = 0; i < n; i += 7)
				b->excluded[i] = 1;
			m.labelsOnGpu = compute;
			if (!compute)
			{
				b->label.resize(n);
				b->resX.resize(n);
				b->resY.resize(n);
				b->modelX.resize(n);
				b->modelY.resize(n);
				b->objectId.assign(n, 0);
				b->tinyMover.resize(n);
				for (size_t i = 0; i < n; ++i)
				{
					b->label[i] = uint8_t(i % 3 == 0 ? CameraModel::Label::Object : CameraModel::Label::Camera);
					b->resX[i] = 0.25f * static_cast<float>(i % 13) - 1.0f;
					b->resY[i] = -0.125f * static_cast<float>(i % 11);
					b->modelX[i] = 8.0f + 1.0e-4f * static_cast<float>(i);
					b->modelY[i] = -2.0e-4f * static_cast<float>(i);
					b->tinyMover[i] = uint8_t(i % 17 == 0 ? 1 : 0);
				}
			}
			m.blocks = b;
			m.absThresholdPx = b->absThresholdPx;
			return m;
		}

		template <class T>
		bool SameBytes(const std::vector<T>& a, const std::vector<T>& b)
		{
			return a.size() == b.size() && (a.empty() || std::memcmp(a.data(), b.data(), a.size() * sizeof(T)) == 0);
		}

		// The blocks the device got are exactly the published ones (every array the mode reads, bit for bit).
		bool SameBlocks(const CameraModel::BlockData& a, const CameraModel::BlockData& b)
		{
			return a.gridW == b.gridW && a.gridH == b.gridH && a.blockSize == b.blockSize && a.absThresholdPx == b.absThresholdPx
				&& a.relThreshold == b.relThreshold && SameBytes(a.label, b.label) && SameBytes(a.resX, b.resX) && SameBytes(a.resY, b.resY)
				&& SameBytes(a.modelX, b.modelX) && SameBytes(a.modelY, b.modelY) && SameBytes(a.tinyMover, b.tinyMover)
				&& SameBytes(a.excluded, b.excluded);
		}

		CameraLink::GuidanceSettings GuideOn()
		{
			CameraLink::GuidanceSettings s;
			s.switches.modelGlobal = true;
			s.switches.narrowWindow = true;
			s.switches.e1Skip = true;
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

			CameraLinkTest::Rig other(2, CameraLinkTest::SynthDims());   // the label fill's graph: P7(1) never published here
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
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());   // Addendum 2: the slot holds the record's 240 x 135 blocks
				CameraModel::CameraMotion slotRec = *link.records[1];
				slotRec.reason = CameraModel::Reason::Ok;
				Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 1, slotRec), L"premise: usable P7(1) published into the slot for Guide()");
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
				if (slotSawCut)
				{
					slotRec.reason = CameraModel::Reason::Cut;
					Assert::IsTrue(CameraLinkTest::RewriteP7Record(rig, 1, slotRec), L"premise: P7(1) slot updated with Reason::Cut before OnCounts()");
				}
				const float ok[4] = { 1e9f, 1e9f, -1.0f, -1.0f };   // no escalation: only the skip can trip
				sched.OnCounts(1, ok, 1.0 / 24);
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam GuidanceScheduler::SetP7Source(LaneLeaseSource) not present]";
				if (slotSawCut)
					Assert::IsFalse(sched.Governor().Tripped(), (L"the slot's fit saw the cut: the skip is confirmed (no trip)" + seamNote).c_str());
				else
					Assert::IsTrue(sched.Governor().Tripped(), L"control: the slot's fit saw no cut: the skip is unconfirmed (trip)");
			}
		}

		// ---- P-CAMERA-ACQUIRE Addendum 2 --------------------------------------------------------------------------------------------

		// RED (fails at 27856214d + 064d540c4: CameraLabelFill takes the record from m_link.FitEntryOf, the P7 pool): the link's pool is
		// EMPTY (FitEntryOf / CausalRecord give nothing); P7(1) is a CRD4 record WITH its blocks in the P7 slot. The fill produces labels in
		// both device modes and the device gets exactly the slot's blocks (Upload: the eight arrays it packs; Compute: grid, block size,
		// excluded and the thresholds), then serves them.
		TEST_METHOD(LabelFillNeedsNoPoolRecord)
		{
			for (const bool compute : { false, true })
			{
				const wchar_t* mode = compute ? L"Compute: " : L"Upload: ";
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());
				NullPoolLink link;
				ModeDevice device;
				device.compute = compute;
				CameraLink::CameraLabelFill fill(*rig.table, link, device, rig.indicator.get());
				fill.SetFieldSource(rig.FieldSource());
				const bool seam = TrySetP7Source(fill, CameraLinkTest::P7SourceOf(rig), 0);
				const std::shared_ptr<const CameraLink::FieldCopy> field = CameraLinkTest::PanJob(1, 8).field;
				const CameraModel::CameraMotion rec = BlockRecord(1, *field, compute);
				Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 1, rec), L"premise: the CRD4 record is in the P7 slot");
				Assert::IsTrue(PublishFieldUnderP7(rig, 1, *field), L"premise: its fit field under P7's stamp");
				std::shared_ptr<const CameraModel::CameraMotion> none;
				Assert::IsFalse(link.FitEntryOf(1, none) || link.CausalRecord(1), L"premise: the pool has no record");
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam CameraLabelFill::SetP7Source(LaneLeaseSource) not present]";

				fill.GapWork()->RunChunk(1000);
				Assert::AreEqual(1, device.produced, (mode + std::wstring(L"labels produced from the slot record alone") + seamNote).c_str());
				Assert::IsTrue(SameBlocks(*rec.blocks, device.got), (mode + std::wstring(L"the device got the slot's blocks, bit for bit")).c_str());
				if (!compute)
				{
					std::vector<float> want;
					Assert::IsTrue(CameraLink::PackLabelTexels(*rec.blocks, want) && want == device.texels, L"Upload: the packed texels");
				}
				SealWith(rig, fill, 1);
				CameraLink::CameraLabelsView v;
				Assert::IsTrue(fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v) && v.available, (mode + std::wstring(L"served")).c_str());
				Assert::AreEqual(field->gridW, v.gridW);
				Assert::AreEqual(field->gridH, v.gridH);
			}
		}

		// Negative control: the slot holds a CRD3 record (the same record, no block section: the CRD4 bytes cut at 611 with the CRD3 magic)
		// while the pool HAS the full record. Nothing is produced, the miss is counted (lane blocked or seal declined) and the consumer
		// gets "unavailable", counted absent. (At 27856214d this fails too: the fill reads the pool and produces.)
		TEST_METHOD(LabelFillAbsentWhenTheSlotRecordHasNoBlocks)
		{
			constexpr size_t kCrd3Bytes = 611;
			constexpr uint32_t kCrd3Magic = 0x43524433u;
			for (const bool compute : { false, true })
			{
				const wchar_t* mode = compute ? L"Compute: " : L"Upload: ";
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());
				NullPoolLink link;
				ModeDevice device;
				device.compute = compute;
				CameraLink::CameraLabelFill fill(*rig.table, link, device, rig.indicator.get());
				fill.SetFieldSource(rig.FieldSource());
				TrySetP7Source(fill, CameraLinkTest::P7SourceOf(rig), 0);
				const std::shared_ptr<const CameraLink::FieldCopy> field = CameraLinkTest::PanJob(1, 8).field;
				const CameraModel::CameraMotion rec = BlockRecord(1, *field, compute);
				link.pool = std::make_shared<const CameraModel::CameraMotion>(rec);
				CameraModel::CameraMotion withBlock = rec;
				CameraLinkTest::SetOnTimeBlock(withBlock, CameraLinkTest::kOnTimeAhead, 0, 0);
				std::vector<uint8_t> pod = CameraLinkTest::SlotPodOf(rig, withBlock);
				Assert::IsTrue(pod.size() > kCrd3Bytes, L"premise: the encoder writes CRD4 (CRD3 + the appended on-time block and block section)");
				pod.resize(kCrd3Bytes);
				std::memcpy(pod.data(), &kCrd3Magic, sizeof(kCrd3Magic));
				CameraModel::CameraMotion decoded;
				Assert::IsTrue(CameraLink::DecodeRecordPod(pod.data(), pod.size(), decoded) && !decoded.blocks, L"premise: a CRD3 record without blocks");
				Assert::IsTrue(CameraLinkTest::PublishP7Bytes(rig, 1, pod), L"premise: the CRD3 record is in the P7 slot");
				Assert::IsTrue(PublishFieldUnderP7(rig, 1, *field), L"premise: its fit field under P7's stamp");

				fill.GapWork()->RunChunk(1000);
				SealWith(rig, fill, 1);
				Assert::AreEqual(0, device.produced, (mode + std::wstring(L"no labels from a slot record without blocks, though the pool has it")).c_str());
				const uint64_t counted = fill.Counters().laneBlocked.load() + fill.Counters().declined.load();
				Assert::IsTrue(counted >= 1, (mode + std::wstring(L"the miss is counted (lane blocked / seal declined)")).c_str());
				const uint64_t absentBefore = fill.Counters().absent.load();
				CameraLink::CameraLabelsView v;
				Assert::IsFalse(fill.LabelsFor(1, CameraLink::CameraConsumer::GrainMap, v) || v.available);
				Assert::AreEqual(absentBefore + 1, fill.Counters().absent.load(), L"counted absent");
			}
		}

		// RED (no ReadP7Slot at the base): the facts come from the slot. Published and honoured; published under a stamp a resync has since
		// moved (not honoured); sealed (accepted); not published. The record is the published one, on-time block included.
		TEST_METHOD(ReadP7SlotFillsTheFactsFromTheSlot)
		{
			PoolLink link;
			link.AddPan(1);
			link.AddPan(2);
			CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());
			Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 1, *link.records[1], CameraLinkTest::kOnTimeAhead, true, 77));
			Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 2, *link.records[2], CameraLinkTest::kOnTimeFlagOriginAhead, false, 78));
			const VpSkeleton::LaneLease lease = CameraLinkTest::P7SourceOf(rig)();
			SlotFacts f;
			bool ok = false;
			Assert::IsTrue(ReadSlot(lease, 1, f, ok), L"CONTRACT: CameraLink::ReadP7Slot(LaneLease, seq, P7SlotRead&) / P7SlotRead exist");
			Assert::IsTrue(ok && f.present && f.stampHonoured && !f.rejected && !f.sealedAccepted, L"1: published, honoured, not sealed yet");
			Assert::AreEqual(link.records[1]->params.h[2], f.rec.params.h[2], L"1: the slot's record");
			Assert::IsTrue(f.rec.blocks != nullptr && f.rec.blocks->gridW == link.records[1]->blocks->gridW, L"1: with its blocks");
			CameraLinkTest::OnTimeBlock ot = CameraLinkTest::OnTimeBlockOf(f.rec, 0);
			Assert::IsTrue(ot.flags == CameraLinkTest::kOnTimeAhead && ot.p2Epoch == 77, L"1: and its on-time block");
			ReadSlot(lease, 2, f, ok);
			Assert::IsTrue(f.present && !f.stampHonoured, L"2: published under a stamp that is no longer frame 2's: not honoured");
			ot = CameraLinkTest::OnTimeBlockOf(f.rec, 0);
			Assert::IsTrue(ot.flags == CameraLinkTest::kOnTimeFlagOriginAhead && ot.p2Epoch == 78, L"2: its on-time block (bridged)");
			ReadSlot(lease, 3, f, ok);
			Assert::IsFalse(f.present, L"3: nothing published");
			rig.table->Find(VpSkeleton::kP7CameraFit)->Seal(1, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::Accepted; });
			ReadSlot(lease, 1, f, ok);
			Assert::IsTrue(f.present && f.sealedAccepted && !f.rejected, L"1 after its seal accepted it: sealed, accepted");
			rig.table->Find(VpSkeleton::kP7CameraFit)->Seal(2, [](const VpAncestry::Header&) { return VpSkeleton::SealReason::StampMismatch; });
			ReadSlot(lease, 2, f, ok);
			Assert::IsTrue(f.rejected && !f.sealedAccepted, L"2 after its seal rejected it: rejected");
		}

		// RED (no OnTimeVerdictOfSlot at the base): the one on-time rule over the slot facts, every combination of present / origin /
		// on-time bit / rejected / stamp honoured / seal accepted / P2 epoch (none now, unchanged, moved) x {PublishOnly, Full}. The bars
		// are the documented rule (DocumentedRule above), plus literal anchor rows.
		TEST_METHOD(OnTimeVerdictOfSlotMatchesTheLinkRule)
		{
			using CameraLink::OnTimeCheck;
			using CameraLink::OnTimeMiss;
			const uint64_t seq = 9, p2AtFit = 40;
			SlotFacts probe;
			OnTimeMiss got = OnTimeMiss::Count;
			Assert::IsTrue(VerdictOfSlot(probe, seq, OnTimeCheck::Full, 0, false, got),
				L"CONTRACT: CameraLink::OnTimeVerdictOfSlot(const P7SlotRead&, seq, OnTimeCheck, p2EpochNow, haveP2EpochNow) / P7SlotRead exist");
			size_t rows = 0, mismatches = 0;
			std::map<OnTimeMiss, size_t> seen;
			std::wstring first;
			for (int bits = 0; bits < 64; ++bits)
				for (int p2 = 0; p2 < 3; ++p2)
					for (const OnTimeCheck c : { OnTimeCheck::PublishOnly, OnTimeCheck::Full })
					{
						SlotFacts f;
						f.present = (bits & 1) != 0;
						const bool ahead = (bits & 2) != 0, onTime = (bits & 4) != 0;
						f.rejected = (bits & 8) != 0;
						f.stampHonoured = (bits & 16) != 0;
						f.sealedAccepted = (bits & 32) != 0;
						f.rec.seq = seq;
						const uint8_t flags = uint8_t((onTime ? CameraLinkTest::kOnTimeFlagOnTime : 0) | (ahead ? CameraLinkTest::kOnTimeFlagOriginAhead : 0));
						Assert::IsTrue(CameraLinkTest::SetOnTimeBlock(f.rec, flags, p2AtFit, 0), L"CONTRACT: CameraMotion::onTimeFlags / p2Epoch");
						const bool haveP2Now = p2 != 0;
						const uint64_t p2Now = p2 == 2 ? p2AtFit + 1 : p2AtFit;
						const OnTimeMiss want = DocumentedRule(f, ahead, onTime, c, p2Now, haveP2Now, p2AtFit);
						VerdictOfSlot(f, seq, c, p2Now, haveP2Now, got);
						++rows;
						++seen[want];
						if (got != want && ++mismatches == 1)
							first = L"bits " + std::to_wstring(bits) + L" p2 " + std::to_wstring(p2) + (c == OnTimeCheck::Full ? L" Full" : L" PublishOnly")
								+ L": want " + MissName(want) + L", got " + MissName(got);
					}
			Assert::AreEqual(size_t(64 * 3 * 2), rows);
			Assert::AreEqual(size_t(0), mismatches, (L"the slot verdict departs from the documented rule, first at " + first).c_str());
			// Literal anchors (not computed by DocumentedRule): the four causes and the on-time answer.
			auto at = [&](bool present, bool ahead, bool onTime, bool rejected, bool honoured, OnTimeCheck c, bool haveP2Now, uint64_t p2Now) {
				SlotFacts f;
				f.present = present;
				f.rejected = rejected;
				f.stampHonoured = honoured;
				f.rec.seq = seq;
				const uint8_t flags = uint8_t((onTime ? CameraLinkTest::kOnTimeFlagOnTime : 0) | (ahead ? CameraLinkTest::kOnTimeFlagOriginAhead : 0));
				CameraLinkTest::SetOnTimeBlock(f.rec, flags, p2AtFit, 0);
				OnTimeMiss m = OnTimeMiss::Count;
				VerdictOfSlot(f, seq, c, p2Now, haveP2Now, m);
				return m;
			};
			Assert::IsTrue(at(false, true, true, false, true, OnTimeCheck::Full, false, 0) == OnTimeMiss::NotPublished, L"not present");
			Assert::IsTrue(at(true, false, true, false, true, OnTimeCheck::PublishOnly, false, 0) == OnTimeMiss::NoAheadPair, L"a seed record");
			Assert::IsTrue(at(true, true, false, false, true, OnTimeCheck::PublishOnly, false, 0) == OnTimeMiss::Bridged, L"bridged");
			Assert::IsTrue(at(true, true, true, true, false, OnTimeCheck::PublishOnly, true, 99) == OnTimeMiss::None, L"publish-only ignores the Full checks");
			Assert::IsTrue(at(true, true, true, true, true, OnTimeCheck::Full, false, 0) == OnTimeMiss::Stale, L"rejected by the seal");
			Assert::IsTrue(at(true, true, true, false, true, OnTimeCheck::Full, true, 41) == OnTimeMiss::Stale, L"the P2 epoch moved");
			Assert::IsTrue(at(true, true, true, false, false, OnTimeCheck::Full, false, 0) == OnTimeMiss::Stale, L"the stamp moved");
			Assert::IsTrue(at(true, true, true, false, true, OnTimeCheck::Full, true, 40) == OnTimeMiss::None, L"on time");
			// Negative control: the table separates every cause, and it pins the ORDER (a rule that judged the on-time bit before the
			// origin would differ on the rows that are both seed and bridged).
			for (const OnTimeMiss m : { OnTimeMiss::None, OnTimeMiss::NoAheadPair, OnTimeMiss::NotPublished, OnTimeMiss::Bridged, OnTimeMiss::Stale })
				Assert::IsTrue(seen[m] > 0, (std::wstring(L"the table reaches ") + MissName(m)).c_str());
			SlotFacts seedBridged;
			seedBridged.present = true;
			Assert::IsTrue(DocumentedRule(seedBridged, false, false, OnTimeCheck::Full, 0, false, 0) == OnTimeMiss::NoAheadPair,
				L"control: a seed record that is also bridged is NoAheadPair (origin before the on-time bit)");
		}

		// RED (fails at 27856214d + 064d540c4: Guide and the lane job ask m_link.OnTimeRecord): the fake link says camera(1) is on time,
		// the P7 slot holds it with the on-time bit CLEAR (published through the lag bridge): the pair runs unguided, miss Bridged, and the
		// lane job does not want it. Control: the bit set: guided, and wanted.
		TEST_METHOD(GuideReadsOnTimeFromTheP7Slot)
		{
			for (const bool onTimeBit : { false, true })
			{
				PoolLink link;
				link.AddPan(1);
				CameraLink::OnTimeMiss why = CameraLink::OnTimeMiss::Count;
				Assert::IsTrue(link.OnTimeRecord(1, CameraLink::OnTimeCheck::Full, why) != nullptr && why == CameraLink::OnTimeMiss::None,
					L"premise: the link's OnTimeRecord says camera(1) is on time");
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());
				const uint8_t flags = onTimeBit ? CameraLinkTest::kOnTimeAhead : CameraLinkTest::kOnTimeFlagOriginAhead;
				Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 1, *link.records[1], flags), L"premise: camera(1) in the P7 slot");
				CameraLink::GuidanceSettings s;
				s.switches.modelGlobal = true;
				CameraLink::GuidanceScheduler sched(link, s);
				const bool seam = TrySetP7Source(sched, CameraLinkTest::P7SourceOf(rig), 0);
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam GuidanceScheduler::SetP7Source(LaneLeaseSource) not present]";
				const CameraLink::GuideResult g = sched.Guide(1, 1.0 / 24);
				if (!onTimeBit)
					Assert::IsTrue(g.frame == nullptr && g.refusal == CameraLink::Refusal::NotOnTime && g.miss == CameraLink::OnTimeMiss::Bridged,
						(L"the slot says bridged: unguided, miss Bridged" + seamNote).c_str());
				else
					Assert::IsTrue(g.frame != nullptr, L"control: the slot says on time: guided");

				CameraLink::GuidanceScheduler laneSched(link, s);
				TrySetP7Source(laneSched, CameraLinkTest::P7SourceOf(rig), 0);
				CameraLink::GuideLaneJob job(laneSched, link);
				const bool jobSeam = TrySetP7Source(job, CameraLinkTest::P7SourceOf(rig), 0);
				job.OnFitDone(1);
				const std::wstring jobNote = jobSeam ? L"" : L" [CONTRACT seam GuideLaneJob::SetP7Source(LaneLeaseSource) not present]";
				Assert::AreEqual(size_t(onTimeBit ? 1 : 0), job.Pending(),
					(onTimeBit ? std::wstring(L"control: on time in the slot: the pair is wanted") : L"bridged in the slot: nothing wanted" + jobNote).c_str());
			}
		}

		// RED (fails at 27856214d + 064d540c4: the stored lane result is matched to the pool's shared_ptr, which does not change): a lane
		// result of pair 2 is used while the slot holds the record it was built from, and refused once P7(2) holds ANOTHER record (the same
		// frame, the same stamp, other content: the P7RecordId differs only in its content hash). Control: the slot rewritten with the SAME
		// record (identical bytes) keeps the lane result.
		TEST_METHOD(LaneResultReusedOnlyForTheSameSlotRecord)
		{
			for (const bool changed : { false, true })
			{
				PoolLink link;
				link.AddPan(2);
				CameraLinkTest::Rig rig(2, CameraLinkTest::SynthDims());
				const CameraModel::CameraMotion built = *link.records[2];
				Assert::IsTrue(CameraLinkTest::PublishP7Record(rig, 2, built), L"premise: camera(2) in the P7 slot");
				CameraLink::GuidanceScheduler sched(link, GuideOn());
				const bool seam = TrySetP7Source(sched, CameraLinkTest::P7SourceOf(rig), 0);
				Assert::IsTrue(sched.PublishLane(2), L"premise: the lane stored the guide of pair 2");
				CameraModel::CameraMotion now = built;
				if (changed)
					now.params.h[2] += 0.5;   // another fit of the same pair: a usable record, other content
				Assert::IsTrue(CameraLinkTest::RewriteP7Record(rig, 2, now), L"premise: P7(2) rewritten in place");
				const CameraLink::GuideResult g = sched.Guide(2);
				Assert::IsTrue(g.frame != nullptr, L"premise: the pair is guided (lane or live)");
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam GuidanceScheduler::SetP7Source(LaneLeaseSource) not present]";
				if (changed)
				{
					Assert::IsFalse(g.fromLane, (L"another slot record: the lane result is refused, the guide is computed live" + seamNote).c_str());
					Assert::AreEqual(uint64_t(0), sched.Counters().fromLane);
				}
				else
					Assert::IsTrue(g.fromLane, L"control: the same slot record: the lane result is used");
			}
		}

		// RED (fails at the base, where Guide asks m_link.OnTimeRecord, which says camera(1) is on time): the scheduler reads the on-time
		// lane's P7 first and the lag bridge's P7 only when the on-time slot is empty (SetP7Source(source, bridge), pinned 2026-12-05).
		//   on-time slot: the on-time record; bridge: a bridged record  -> guided (the on-time slot wins; control, passes at the base too)
		//   on-time slot empty; bridge: the bridged record              -> unguided, miss Bridged (the bridge was read)
		//   both empty                                                  -> unguided, miss NotPublished
		TEST_METHOD(GuideReadsTheBridgeSlotOnlyWhenTheOnTimeSlotIsEmpty)
		{
			for (int c = 0; c < 3; ++c)
			{
				PoolLink link;
				link.AddPan(1);
				CameraLinkTest::Rig onTime(2, CameraLinkTest::SynthDims()), bridge(2, CameraLinkTest::SynthDims());
				if (c == 0)
					Assert::IsTrue(CameraLinkTest::PublishP7Record(onTime, 1, *link.records[1], CameraLinkTest::kOnTimeAhead), L"premise: on time");
				if (c <= 1)
					Assert::IsTrue(CameraLinkTest::PublishP7Record(bridge, 1, *link.records[1], CameraLinkTest::kOnTimeFlagOriginAhead),
						L"premise: the bridged record in the lag bridge");
				CameraLink::GuidanceSettings s;
				s.switches.modelGlobal = true;
				CameraLink::GuidanceScheduler sched(link, s);
				const bool seam = CameraLinkTest::TrySetP7Sources(sched, CameraLinkTest::P7SourceOf(onTime), CameraLinkTest::P7SourceOf(bridge), 0);
				const std::wstring seamNote = seam ? L"" : L" [CONTRACT seam GuidanceScheduler::SetP7Source(source, bridge) not present]";
				const CameraLink::GuideResult g = sched.Guide(1, 1.0 / 24);
				if (c == 0)
					Assert::IsTrue(g.frame != nullptr, L"control: the on-time slot holds camera(1): guided");
				else if (c == 1)
					Assert::IsTrue(g.frame == nullptr && g.miss == CameraLink::OnTimeMiss::Bridged,
						(L"on-time slot empty: the bridge's record is read, bridged" + seamNote).c_str());
				else
					Assert::IsTrue(g.frame == nullptr && g.miss == CameraLink::OnTimeMiss::NotPublished,
						(L"both slots empty: not published" + seamNote).c_str());
			}
		}
	};
}
