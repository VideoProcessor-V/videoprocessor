// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>
#include "CameraExtension.h"

#include "CameraDump.h"
#include "CameraLabelFill.h"
#include "CameraLabelsOwnerFill.h"
#include "CameraLabelProducer.h"
#include "CameraLane.h"
#include "CameraLinkCore.h"
#include "CameraStatus.h"
#include "GuidanceAdapter.h"
#include "GuidanceCountsRing.h"
#include "GuidanceStatus.h"

#include <DebugLog.h>

#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/modules/control/skeleton/SceneRecordReader.h>
#include <VP-V/modules/control/skeleton/SkeletonAccess.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/input/source_analysis/events/shared/CutFadeJudge.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>

#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>

namespace Vpv
{
	namespace Camera
	{
		namespace
		{
			// M6 / M-02: whether the skeleton lane declares P8 (the camera's diagnostics consumer) for the live camera. ONE constant
			// for both the declaration (LiveCameraDemand) and the label fill's storage binding. False today (G-A4: P8 stays on the bridge).
			constexpr bool kSkeletonDeclaresP8 = false;
			inline bool SkeletonDeclaresP8() { return kSkeletonDeclaresP8; }   // a call (not a constant condition) at the use sites
			constexpr uint64_t kEarlyRefreshFrames = 8;
			constexpr uint64_t kRefreshEvery = 16;

			std::atomic<unsigned long long>& Faults()
			{
				static std::atomic<unsigned long long> n{ 0 };
				return n;
			}

			bool DumpRequested()
			{
				char* value = nullptr;
				size_t size = 0;
				bool on = false;
				if (_dupenv_s(&value, &size, "VP_CAMERA_DUMP") == 0 && value)
				{
					on = std::strcmp(value, "1") == 0;
					free(value);
				}
				return on;
			}

			const char* RegistrationName(VpSkeleton::SkeletonMemo::Registration reg)
			{
				using Reg = VpSkeleton::SkeletonMemo::Registration;
				switch (reg)
				{
				case Reg::Registered: return "registered";
				case Reg::Replaced: return "replaced";
				case Reg::NotOwner: return "not owner";
				case Reg::NotInCatalog: return "not in catalog";
				case Reg::AlreadyRegistered: return "already registered";
				case Reg::BadDefaults: return "bad defaults";
				}
				return "unknown";
			}
		}

		struct CameraHostState
		{
			explicit CameraHostState(const void* h) : host(h), ownerGen(VpFrameAnalysis::SourceFrameTap::Generation(h)),
				seenEpoch(VpFrameAnalysis::SourceFrameTap::Epoch()) {}
			const void* host;
			const uint64_t ownerGen;   // tap generation of the renderer this state was built for (address reuse = stale)
			uint64_t seenEpoch;
			FrameAnalysis::Store* builtStore = nullptr;   // the store the core references

			Skeleton::Settings settings;
			CameraSettings cam;                         // [vpv.camera] (K3), Original applied
			std::shared_ptr<CameraLink::CameraDump> dumpWriter;   // VP_CAMERA_DUMP=<dir>; null = no writer, no thread
			std::atomic<bool> active{ false };
			std::atomic<bool> reporting{ false };   // off, but an invalid key is being shown
			bool sealHooked = false;
			bool dump = false;
			std::string problem;                        // why there is no core (visible)

			// Camera live (render thread). Members are declared in dependency order (destroyed in reverse): the table outlives the core's
			// worker, the core outlives what refers to it. ReleaseLive undoes them explicitly in the detach order of the header.
			bool fitWanted = false;                     // camera_link report + camera_model on (p7Wanted)
			bool guideWanted = false;                   // ... and any camera_meas_* switch on
			bool labelsWanted = false;                  // ... and labels are wanted (overlay, a use switch, camera_labels_gpu)
			bool aheadWanted = false;                   // ... and camera_ahead_fit on (the fit reads the ahead NVOF pair, FlowOf)
			bool guideLocked = false;                   // a camera_meas_* switch is set but the guidance lock holds it off (shown)
			bool aheadDeterministic = false;            // camera_ahead_fit set, but the run is deterministic: the bridge path (shown)
			Skeleton::IExternalDemand* demand = nullptr;   // AHEAD FIT: the skeleton's demand entry the P7 demand was declared through (null = none)
			bool liveBuilt = false;                     // lane built and the core attached to it
			bool graphRefused = false;                  // the registry refused the camera graph (until the next settings change)
			bool liveLabelsGpu = false;                 // camera_labels_gpu the live parts were built with
			FitSwitches liveFit;                        // camera_fit_* the live parts were built with
			std::string liveWait;                       // why the fit is not running yet (shown as the status line)
			bool liveWaitIsFault = false;               // ... and whether that is a downgrade the Fallbacks list must name
			pl_gpu gpu = nullptr;
			VpMotion::IVectorEngine* engine = nullptr;  // the engine the live parts were built over (never used past ReleaseLive)
			std::shared_ptr<VpIndicator::Indicator> indicator;   // keeps the Indicator the lane's stamps and the P4 reader read alive
			std::string engineProblem;                  // the engine is absent (visible)
			std::string graphProblem;                   // the camera graph was refused (visible)
			std::string seedProblem;                    // F2: the engine has fields but no optical-flow seed (visible camera_fit)
			uint64_t lastFieldNoted = 0;
			CameraLink::TimingFacts timing; std::weak_ptr<const VpIndicator::Indicator> timingIndicator;
			bool haveTiming = false; VpIndicator::Stamp timingStamp{};
			std::atomic<double> periodSeconds{ 0.0 };   // the latched source period (0 = unknown): the guide lane's nextPairSeconds
			std::atomic<std::thread::id> renderThread{ std::thread::id() };
			std::atomic<unsigned long long> sceneUnknown{ 0 };   // pairs described without a scene record (cut / fade unknown)
			CameraLink::CameraLane lane;
			std::mutex coreHookMutex;                           // serializes st->core lifetime vs FrameSeal/Indicator reader hooks
			std::unique_ptr<CameraLink::CameraLinkCore> core;   // render thread only
			std::unique_ptr<CameraLink::CameraLabelProducer> labelProducer;
			std::unique_ptr<CameraLink::CameraLabelFill> labelFill;
			std::unique_ptr<CameraLink::CameraLabelProducer> onTimeLabelProducer;
			std::unique_ptr<CameraLink::CameraLabelFill> onTimeLabelFill;
			std::shared_ptr<std::atomic<bool>> onTimeLiveAlive;
			std::unique_ptr<CameraLink::CameraGuidanceAdapter> adapter;
			int builtGridW = 0;
			int builtGridH = 0;
			std::atomic<bool> p8OwnerFillRegistered{ false };
			uint64_t adapterEra = 0;   // W1-C2a A3: the engine's validity epoch (FieldEra) the adapter last saw (0 = none yet)

			uint64_t frames = 0;
			int64_t lastBeginSeq = 0;
			uint64_t lastAfterRenderSeq = 0;
			std::chrono::steady_clock::time_point lastDump;
			bool haveDump = false;

			std::mutex statusMutex;
			std::vector<std::string> fallbackLines;
			std::vector<std::string> lines;
			std::string fullText;
		};

		// Host-level record (matching SkeletonModule::HostRecord) created at GpuCreated / first OnFrame
		// even while camera_link == off so renderThread and off-render-thread SettingsApplied deferral
		// always work without racing FrameSeal::AddProvider, CameraHostState publication, or pl_gpu calls (BLKR-1).
		struct CameraHostRecord
		{
			explicit CameraHostRecord(const void* h) : host(h) {}
			const void* host;
			std::atomic<const void*> plGpu{ nullptr };
			std::atomic<std::thread::id> renderThread{ std::thread::id() };
			std::shared_ptr<CameraHostState> state;   // std::atomic_load / atomic_store
			struct PendingSettingsReconcile
			{
				bool pending = false;
				int originalFlag = -1;
				bool hasSections = false;
				bool hasSkeleton = false;
				bool hasCamera = false;
				std::map<std::string, std::string> skeletonValues;
				std::map<std::string, std::string> cameraValues;
				bool refreshFile = false;
			};
			std::atomic<bool> pendingReconcileFlag{ false };
			std::mutex pendingReconcileMutex;
			PendingSettingsReconcile pendingReconcile;
		};

		namespace
		{
			// K3: starts, keeps or stops the dump writer. It exists only while VP_CAMERA_DUMP names a directory and a core can feed
			// it (camera_link = report); with the variable unset no object and no thread exist.
			void ReconcileDump(CameraHostState& st, const CameraSettings& cam)
			{
				const std::string dir = CameraLink::CameraDump::DirectoryFromEnvironment();
				if (dir.empty() || !st.core)
				{
					if (st.core)
						st.core->SetDump(nullptr);
					st.dumpWriter.reset();   // joins the writer thread, which writes what is queued first
					return;
				}
				CameraLink::DumpConfig cfg;
				cfg.directory = dir;
				cfg.clip = CameraLink::CameraDump::ClipFromEnvironment();
				cfg.mode = (cam.ModelWanted() && cam.meas.Any()) ? "engine_camera" : "engine";
				if (st.dumpWriter && st.dumpWriter->Config().directory == cfg.directory && st.dumpWriter->Config().clip == cfg.clip &&
					st.dumpWriter->Config().mode == cfg.mode)
				{
					st.core->SetDump(st.dumpWriter);   // the same writer on a rebuilt core
					return;
				}
				st.core->SetDump(nullptr);
				st.dumpWriter.reset();
				st.dumpWriter = std::make_shared<CameraLink::CameraDump>(cfg, true);
				st.core->SetDump(st.dumpWriter);
			}
		}

		namespace
		{
			enum class FrameDescribed { Missing, Present };

			// The picture rectangle of frame `seq` from the store's IDENTITY group ONLY (any thread: the store has its own mutex). The
			// picture is source identity, not a P4 / scene fact: this reads no scene group (cut / fade come from SceneFactsOf). Missing = no
			// record at all (never begun, evicted); Present = a record (the picture is copied only when the identity group was measured).
			FrameDescribed ReadIdentityPicture(FrameAnalysis::Store* store, uint64_t seq, CameraModel::Rect* picture)
			{
				if (!store)
					return FrameDescribed::Missing;
				FrameAnalysis::Record rec;
				const FrameAnalysis::ReadStatus status = store->Read(seq, FrameAnalysis::Use::SingleFrame, FrameAnalysis::kIdentity, rec);
				if (status == FrameAnalysis::ReadStatus::Missing)
					return FrameDescribed::Missing;
				if (status != FrameAnalysis::ReadStatus::Ok)
					return FrameDescribed::Present;   // disabled or not measured: present without a picture
				if (picture && !rec.id.picture.Empty())
				{
					picture->left = rec.id.picture.left;
					picture->top = rec.id.picture.top;
					picture->right = rec.id.picture.right;
					picture->bottom = rec.id.picture.bottom;
				}
				return FrameDescribed::Present;
			}

			// cut / fade of frame `seq` from the SCENE PRODUCT (U7 over two P4 records acquired through the skeleton memo), never from the
			// store's scene group. Render thread: SceneGroupOf (get-or-compute-and-publish through IExternalDemand -> SkeletonModule::SceneOf).
			// Any other thread (the camera worker): SceneRecordReader::AcquireScene, which peeks the published product and, off the render
			// thread, never fills it (MUST-9). False = not answered (cut / fade false): the caller counts it as sceneUnknown, visibly.
			bool SceneFactsOf(const CameraHostState& st, uint64_t seq, bool& cut, bool& fade, double* gOut = nullptr, double* oOut = nullptr)
			{
				cut = fade = false;
				if (gOut) *gOut = 1.0;
				if (oOut) *oOut = 0.0;
				const char* why = nullptr;
				if (st.renderThread.load(std::memory_order_relaxed) == std::this_thread::get_id())
				{
					FrameAnalysis::Scene scene;
					if (!Vpv::Skeleton::SceneGroupOf(st.host, seq, scene, &why)) return false;
					cut = scene.cut; fade = scene.fade;
				}
				else
				{
					VpSkeleton::SceneRecordReader::SceneVerdict verdict; if (st.host) { if (!VpSkeleton::SceneRecordReader::AcquireSceneForOwner(st.host, seq, verdict, &why)) return false; } else
					if (!VpSkeleton::SceneRecordReader::AcquireScene(seq, verdict, &why)) return false;
					cut = verdict.cut; fade = verdict.fade;
				}
				Skeleton::IExternalDemand* dem = (fade && (gOut || oOut) && st.host) ? Vpv::Skeleton::Demand() : nullptr;
				Skeleton::SceneFacts sf;
				if (dem && dem->SceneFactsOf(st.host, seq, sf) && sf.valid && sf.prevSpread > 0u && sf.curSpread > 0u)
				{
					const double k = 1.0 / VpUnit::CutFadeJudge::kP4CodesPerEightBit;
					VpUnit::CutFadeJudge::FadeIn fi{}; fi.meanA = float(sf.prevMean * k); fi.meanB = float(sf.curMean * k);
					fi.spreadA = float(sf.prevSpread * k); fi.spreadB = float(sf.curSpread * k); fi.previousStep = fi.meanB - fi.meanA;
					VpUnit::CutFadeJudge::FadeParams fp{}; fp.u7FadeConfirmed = true;
					const auto fo = VpUnit::CutFadeJudge::FadeFit(fi, fp);
					if (std::isfinite(fo.gain) && fo.gain > 0.0f && std::isfinite(fo.offset))
					{ const double ig = 1.0 / fo.gain, io = -double(fo.offset) * ig; if (gOut) *gOut = ig; if (oOut) *oOut = io; }
				}
				return true;
			}

			// The PairFactsProvider of the core (render thread: the engine is render-thread only). Timing stays with the producer's latched
			// PairTiming (film lock, measured rate); no timestamps are passed (a cadence-converted source would alternate).
			bool DescribePair(CameraHostState& st, VpMotion::IVectorEngine& engine, FrameAnalysis::Store* store,
				const CameraLink::FieldCopy& f, CameraLink::PairDescription& d)
			{
				d = CameraLink::PairDescription();
				CameraLink::PairFacts& facts = d.facts;
				facts.spansSlip = engine.PairSpansSlip(f.pairFrom, f.pairTo);
				VpMotion::GlobalVec g;
				if (engine.GlobalFromEngine() && engine.EngineGlobal(f.pairTo, g) && g.valid)
				{
					facts.haveEngineGlobal = true;
					facts.engineGx = g.x;
					facts.engineGy = g.y;
				}
				bool cut = false, fade = false;
				ReadIdentityPicture(store, f.pairTo, &facts.picture);
				double ig = 1.0, io = 0.0;
				const bool have = SceneFactsOf(st, f.pairTo, cut, fade, &ig, &io);
				facts.cut = cut; facts.fade = fade; facts.SetFadePrior(ig, io);
				if (!have)
					st.sceneUnknown.fetch_add(1, std::memory_order_relaxed);
				d.uniqueFramesBetween = 1;   // an engine pair is two adjacent UNIQUE source frames
				return true;
			}

			// AHEAD FIT: the facts of an ahead pair (render thread). The matcher has not estimated it yet, so the engine's render-time facts
			// do not exist for it: no slip by construction (FlowOf serves a pair only under the vectors-valid state, never across a resync /
			// gap / format change), the engine's whole-frame motion comes with the copy (CameraLinkCore sets it), the picture and the scene
			// from the frame-analysis store when the frame is described already (else counted as camera_scene, as for every pair).
			bool DescribeAhead(CameraHostState& st, FrameAnalysis::Store* store, const CameraLink::FieldCopy& f, CameraLink::PairDescription& d)
			{
				d = CameraLink::PairDescription();
				bool cut = false, fade = false;
				ReadIdentityPicture(store, f.pairTo, &d.facts.picture);
				double ig = 1.0, io = 0.0;
				const bool have = SceneFactsOf(st, f.pairTo, cut, fade, &ig, &io);
				d.facts.cut = cut; d.facts.fade = fade; d.facts.SetFadePrior(ig, io);
				if (!have)
					st.sceneUnknown.fetch_add(1, std::memory_order_relaxed);
				d.uniqueFramesBetween = 1;
				return true;
			}

			// AHEAD FIT: the ahead pair of `seq` from the engine (render thread: FlowOf's contract), copied at once (the view dies at the
			// next FlowOf) with its whole-frame motion, worked out exactly as the engine does for its own record (MotionAhead::FlowGlobal on
			// the forward vectors and costs, one engine cell = cellEnginePx x enginePxToSource source px, usable at ambiguity < 0.9).
			CameraLink::AheadRefusal TakeAhead(VpMotion::IVectorEngine& engine, uint64_t seq, float trustToleranceEnginePx, CameraLink::AheadCopy& out)
			{
				// G-A3 (audit F1): the epoch is read BEFORE and AFTER FlowOf; FieldEra may move from another thread in between, and then the pair's
				// provenance is unknown: refused and counted (aheadEpochRace), never stamped with a guess.
				const uint64_t e0 = engine.FieldEra();
				VpMotion::FlowView v;
				// P-NVOF-SPLIT (owner decision 2026-12-05): the camera fit reads its OWN optical-flow pair (CameraFlowOf: its own unhinted
				// session), never the shared hinted one the de-judder reads; a pair without a camera stream is NoPair, shown.
				if (!engine.CameraFlowOf(seq, v))
					return CameraLink::AheadRefusal::NoPair;
				const uint64_t e1 = engine.FieldEra();
				if (e0 != e1)
					return CameraLink::AheadRefusal::EpochMoved;
				const CameraLink::AheadRefusal r = CameraLink::CopyAhead(v, seq, trustToleranceEnginePx, out);
				if (r != CameraLink::AheadRefusal::None)
					return r;
				out.epoch = e0;
				return r;
			}

			// The ahead pair's whole-frame motion, worked out exactly as the engine does for its own record (MotionAhead::FlowGlobal on the
			// forward vectors and costs, one engine cell = cellEnginePx x enginePxToSource source px, usable at ambiguity < 0.9). Runs on the
			// camera WORKER (audit F3), pure CPU.
			// F89: pass the validated active picture rectangle (from the identity store or shared P4 black-bar validator)
			// into FlowGlobal so static black bars do not outvote the active picture's camera pan.
			void AheadGlobal(CameraLink::AheadCopy& out, FrameAnalysis::Store* store, const void* host)
			{
				float g[4] = {}, second[4] = {};
				if (out.haveProducerGlobal)   // W1-C3: the producer voted it once (same FlowGlobal, same inputs, general on): read, not recomputed
					for (int k = 0; k < 4; ++k)
						g[k] = out.producerGlobal[k];
				else
				{
					int activeRect[4] = {};
					bool hasActiveRect = false;
					CameraModel::Rect pic{};
					if (ReadIdentityPicture(store, out.pairTo, &pic) == FrameDescribed::Present)
						hasActiveRect = CameraLink::ComputeAheadActiveRect(out, pic, activeRect);
					if (!hasActiveRect && host != nullptr && out.engineW > 0 && out.engineH > 0 && out.enginePxToSource > 0.0)
					{
						const double ey = (out.enginePxToSourceY > 0.0) ? out.enginePxToSourceY : out.enginePxToSource;
						const int rasterW = static_cast<int>(std::lround(static_cast<double>(out.engineW) * out.enginePxToSource));
						const int rasterH = static_cast<int>(std::lround(static_cast<double>(out.engineH) * ey));
						VpSkeleton::SceneRecordReader::ActivePictureRect p4Pic{};
						if (VpSkeleton::SceneRecordReader::AcquireValidatedActivePictureForOwner(host, out.pairTo, rasterW, rasterH, p4Pic))
						{
							pic.left = static_cast<double>(p4Pic.left);
							pic.top = static_cast<double>(p4Pic.top);
							pic.right = static_cast<double>(p4Pic.right);
							pic.bottom = static_cast<double>(p4Pic.bottom);
							hasActiveRect = CameraLink::ComputeAheadActiveRect(out, pic, activeRect);
						}
					}
					MotionAhead::FlowGlobal(out.forward, out.forwardCost, out.gridW, out.gridH, g, second,
						true, hasActiveRect ? activeRect : nullptr);
				}
				out.globalValid = g[3] > 0.5f && g[2] < 0.9f;
				out.globalX = out.CellSourcePx() * static_cast<double>(g[0]);
				out.globalY = out.CellSourcePxY() * static_cast<double>(g[1]);
			}

			// The timing the fit latches (film lock when the cadence is locked, else the measured source rate). Relatched only when it moved
			// by more than 1%: a relatch resets the fit's timing basis.
			void UpdateTiming(CameraHostState& st, Resync::HostResync* resync, FrameAnalysis::Store* store, const std::shared_ptr<VpIndicator::Indicator>& indicator, uint64_t seq)
			{
				constexpr VpIndicator::CounterMask kMask = VpIndicator::Bit(VpIndicator::kFull) | VpIndicator::Bit(VpIndicator::kTiming);
				CameraLink::TimingFacts t;
				if (resync) t.measuredSourceHz = resync->measuredRateHz.load(std::memory_order_relaxed);
				const VpIndicator::Stamp curStamp = indicator ? indicator->StampOf(seq) : VpIndicator::Stamp{};
				const bool latchedSameEra = st.haveTiming && (!indicator || (st.timingIndicator.lock() == indicator && VpIndicator::SameFor(st.timingStamp, curStamp, kMask)));
				const bool prevSameEra = (seq > 1) && (!indicator || VpIndicator::TemporalValid(*indicator, seq - 1, seq, kMask));
				CameraLink::CadenceRead read = CameraLink::CadenceRead::None;
				double filmHz = 0.0;
				if (store && seq > 1 && prevSameEra)
				{
					FrameAnalysis::Record rec;
					const FrameAnalysis::Use readUse = indicator ? FrameAnalysis::Use::SingleFrame : FrameAnalysis::Use::Temporal;
					read = CameraLink::CadenceReadOf(store->Read(seq - 1, readUse, FrameAnalysis::kCadence, rec));
					if (read == CameraLink::CadenceRead::Ok) filmHz = rec.cadence.filmHz;
				}
				CameraLink::ResolveEraCadenceRead(t, read, filmHz, prevSameEra, latchedSameEra, st.timing);
				st.timingIndicator = indicator; st.timingStamp = curStamp;
				auto moved = [](double a, double b) { const bool ap = std::isfinite(a) && a > 0.0, bp = std::isfinite(b) && b > 0.0; return ap != bp || (ap && std::fabs(a - b) > 0.01 * b); };
				if (latchedSameEra && st.timing.cadenceLocked == t.cadenceLocked && !moved(st.timing.measuredSourceHz, t.measuredSourceHz) &&
					!moved(st.timing.filmHz, t.filmHz))
					return;
				st.timing = t; st.haveTiming = true;
				const double hz = (t.cadenceLocked && std::isfinite(t.filmHz) && t.filmHz > 0.0) ? t.filmHz : t.measuredSourceHz;
				double period = 0.0; (void)CameraLink::ValidRatePeriod(hz, period); st.periodSeconds.store(period, std::memory_order_relaxed);
				if (st.core)
				{
					st.core->SetTimingFacts(t);
					if (st.core->Producer())
						st.core->Producer()->NoteTiming();   // the worker relatches before its next fit
				}
			}
		}

		CameraExtension::CameraExtension(Skeleton::ConfigLoader loader, EngineDirectoryProvider engines)
			: loader_(std::move(loader)), engines_(std::move(engines)) {}

		CameraExtension::~CameraExtension()
		{
			std::vector<std::shared_ptr<CameraHostState>> all;
			records_.ForEach([&all](const void*, const std::shared_ptr<CameraHostRecord>& rec) {
				if (const std::shared_ptr<CameraHostState> st = std::atomic_load(&rec->state))
					all.push_back(st);
			});
			for (const std::shared_ptr<CameraHostState>& st : all)
				Teardown(st, false);
		}

		std::shared_ptr<CameraHostRecord> CameraExtension::RecordOf(const void* host, bool create) const
		{
			if (!host)
				return nullptr;
			if (std::shared_ptr<CameraHostRecord> rec = records_.Find(host))
				return rec;
			if (!create)
				return nullptr;
			std::lock_guard<std::mutex> lock(recordCreateMutex_);
			if (std::shared_ptr<CameraHostRecord> rec = records_.Find(host))
				return rec;
			std::shared_ptr<CameraHostRecord> made = std::make_shared<CameraHostRecord>(host);
			if (records_.Put(host, made))
				return made;
			return records_.Find(host);
		}

		std::shared_ptr<CameraHostState> CameraExtension::StateOf(const void* host) const
		{
			const std::shared_ptr<CameraHostRecord> rec = records_.Find(host);
			return rec ? std::atomic_load(&rec->state) : nullptr;
		}

		void CameraExtension::RecordRenderThread(const void* host)
		{
			if (!host)
				return;
			if (const std::shared_ptr<CameraHostRecord> rec = RecordOf(host, true))
			{
				const std::thread::id tid = std::this_thread::get_id();
				rec->renderThread.store(tid, std::memory_order_release);
				if (const std::shared_ptr<CameraHostState> st = std::atomic_load(&rec->state))
					st->renderThread.store(tid, std::memory_order_release);
			}
		}

		std::thread::id CameraExtension::RenderThreadOf(const void* host) const
		{
			if (const std::shared_ptr<CameraHostRecord> rec = records_.Find(host))
				return rec->renderThread.load(std::memory_order_acquire);
			return std::thread::id();
		}

		P8StorageBinding BindP8Storage(bool skeletonDeclaresP8, Skeleton::IExternalDemand* demand, const void* host,
			VpSkeleton::LaneLeaseSource bridge)
		{
			P8StorageBinding b;
			if (skeletonDeclaresP8 && demand != nullptr)
			{
				b.publishedOutside = true;
				b.source = [demand, host]() { return demand->LeaseFor(host, VpSkeleton::kP8CameraLabels); };
			}
			else
				b.source = std::move(bridge);
			return b;
		}

		std::string CameraExtension::LagBridgeText()
		{
			return "private lag bridge (P7 / P8 sealed at N+" + std::to_string(static_cast<int>(CameraLink::CameraLane::kSealLag)) +
				" in the camera's own table, not in the skeleton slots) until SK-W2";
		}

		bool CameraExtension::Active(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st && st->active.load(std::memory_order_acquire);
		}
		CameraLink::CameraLinkCore* CameraExtension::CoreOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? st->core.get() : nullptr;
		}
		size_t CameraExtension::HostStates() const
		{
			size_t n = 0;
			records_.ForEach([&n](const void*, const std::shared_ptr<CameraHostRecord>& rec) {
				if (std::atomic_load(&rec->state) != nullptr)
					++n;
			});
			return n;
		}
		const void* CameraExtension::StoreOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st && st->core ? st->builtStore : nullptr;
		}

		void* CameraExtension::Query(const char* iid)
		{
			if (!iid)
				return nullptr;
			if (std::strcmp(iid, kQueryId) == 0)
				return this;
			if (std::strcmp(iid, CameraLink::kCameraDirectoryQueryId) == 0)
			{
				struct LinkDirectory final : CameraLink::ICameraLinkDirectory
				{
					const CameraExtension* ext = nullptr;
					explicit LinkDirectory(const CameraExtension* e) : ext(e) {}
					CameraLink::ICameraLink* LinkFor(const void* host) const override
					{
						CameraLink::CameraLinkCore* core = ext ? ext->CoreOf(host) : nullptr;
						return core ? core->Link() : nullptr;
					}
				};
				if (!linkDirectory_)
					linkDirectory_ = std::make_shared<LinkDirectory>(this);
				return linkDirectory_.get();
			}
			return nullptr;
		}

		CameraSettings CameraExtension::CameraSettingsOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? st->cam : CameraSettings();
		}
		const CameraLink::CameraDump* CameraExtension::DumpOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? st->dumpWriter.get() : nullptr;
		}
		bool CameraExtension::FitWanted(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st && st->fitWanted;
		}
		bool CameraExtension::LiveBuilt(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st && st->liveBuilt;
		}
		const CameraLink::CameraLane* CameraExtension::LaneOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? &st->lane : nullptr;
		}
		CameraLink::CameraGuidanceAdapter* CameraExtension::AdapterOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? st->adapter.get() : nullptr;
		}
		std::string CameraExtension::EngineProblemOf(const void* host) const
		{
			const std::shared_ptr<CameraHostState> st = StateOf(host);
			return st ? st->engineProblem : std::string();
		}

		void CameraExtension::OnLifecycle(RE::LifecycleFacts& f)
		{
			if (!f.host)
				return;
			switch (f.kind)
			{
			case RE::Lifecycle::GpuCreated:
				RecordRenderThread(f.host);
				if (const std::shared_ptr<CameraHostRecord> rec = RecordOf(f.host, true))
					rec->plGpu.store(static_cast<const void*>(f.gpu), std::memory_order_release);   // kept so a camera switched on later gets it
				Reconcile(f.host, -1, f.gpu);
				break;
			case RE::Lifecycle::SettingsApplied:
			{
				const std::thread::id rtid = RenderThreadOf(f.host);
				if (rtid != std::thread::id() && rtid != std::this_thread::get_id())
				{
					// BLKR-1 / HIGH-1: Defer off-render-thread settings apply to the render thread so FrameSeal,
					// CameraHostState publication, and GPU resources (FieldReadbackRing, CameraLabelProducer,
					// GuidanceCountsRing) are never mutated or destroyed off-thread.
					if (const std::shared_ptr<CameraHostRecord> rec = RecordOf(f.host, true))
					{
						{
							std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
							rec->pendingReconcile.pending = true;
							rec->pendingReconcile.originalFlag = f.code != 0 ? 1 : 0;
							if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
							{
								rec->pendingReconcile.hasSections = true;
								rec->pendingReconcile.hasSkeleton = sections->skeleton != nullptr;
								rec->pendingReconcile.hasCamera = sections->camera != nullptr;
								rec->pendingReconcile.skeletonValues = sections->skeleton ? *sections->skeleton : std::map<std::string, std::string>();
								rec->pendingReconcile.cameraValues = sections->camera ? *sections->camera : std::map<std::string, std::string>();
								rec->pendingReconcile.refreshFile = false;
							}
							else
							{
								rec->pendingReconcile.hasSections = false;
								rec->pendingReconcile.hasSkeleton = false;
								rec->pendingReconcile.hasCamera = false;
								rec->pendingReconcile.skeletonValues.clear();
								rec->pendingReconcile.cameraValues.clear();
								rec->pendingReconcile.refreshFile = true;
							}
							rec->pendingReconcileFlag.store(true, std::memory_order_release);
						}
						if (f.code != 0)
						{
							// HIGH-1: Live VP-V -> Original off the render thread: immediately step down non-GPU worker
							// and skeleton external demand (zero pl_gpu calls), and arm the render-thread Original drain hook.
							if (const std::shared_ptr<CameraHostState> st = std::atomic_load(&rec->state))
							{
								st->active.store(false, std::memory_order_release);
								st->reporting.store(false, std::memory_order_release);
								{
									std::lock_guard<std::mutex> lk(st->coreHookMutex);
									if (st->core)
										st->core->StopWorker();
								}
								if (Skeleton::IExternalDemand* demand = Skeleton::Demand())
									demand->ClearExternalDemand(f.host, st.get());
							}
							Hub::ExtensionHub::Instance().NotePendingOriginalDrain(f.host);
						}
					}
					break;
				}
				if (const RE::AppliedVpvSections* sections = static_cast<const RE::AppliedVpvSections*>(f.appliedSections))
					Reconcile(f.host, f.code != 0 ? 1 : 0, nullptr, sections);   // CORE-3: the renderer's own values, no file access
				else
					Reconcile(f.host, f.code != 0 ? 1 : 0, nullptr, nullptr, true);   // no sections delivered: the file fallback, read once
				break;
			}
			case RE::Lifecycle::GpuReleased:
			case RE::Lifecycle::Shutdown:
			{
				if (const std::shared_ptr<CameraHostRecord> rec = records_.Find(f.host))
				{
					{
						std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
						rec->pendingReconcile = CameraHostRecord::PendingSettingsReconcile();
						rec->pendingReconcileFlag.store(false, std::memory_order_release);
					}
					rec->plGpu.store(nullptr, std::memory_order_release);
					if (const std::shared_ptr<CameraHostState> st = std::atomic_load(&rec->state))
						Teardown(st, true);
				}
				records_.Remove(f.host, true);
				ClearCachedSettings(f.host);
				break;
			}
			default:
				break;
			}
		}

		void CameraExtension::OnOriginalPathwayRenderDrain(const void* host)
		{
			if (!host)
				return;
			RecordRenderThread(host);
			DrainPendingReconcile(host);
		}

		// ---- camera live ---------------------------------------------------------------------------------------------------

		VpMotion::IVectorEngine* CameraExtension::FindEngine(const void* host) const
		{
			VpMotion::IVectorEngineDirectory* directory = engines_ ? engines_() :
				static_cast<VpMotion::IVectorEngineDirectory*>(Hub::ExtensionHub::Instance().Query(VpMotion::kVectorEngineQueryId));
			return directory ? directory->EngineFor(host) : nullptr;
		}

		// Detach order (render thread, renderMutex held; the LOCK RULE in GuidanceAdapter.h applies): the adapter clears the engine's hook
		// FIRST and then the fit-done observer (it waits for a call in flight on the camera worker); then the core drops its engine,
		// providers and graph (DetachGraph joins the camera worker: nothing reads the table or the Indicator after it); then the label
		// fill / producer (GPU objects: the device is still alive here), the table, and last the engine pointer and the Indicator.
		void CameraExtension::ReleaseLive(CameraHostState& st)
		{
			if (st.adapter)
			{
				// The engine is called only while it is KNOWN valid: the directory still returns this very pointer for this host. A renderer
				// that died without GpuReleased (a stale tap), or an engine that is gone, is dropped without a call.
				const bool engineValid = st.engine != nullptr && FindEngine(st.host) == st.engine;
				st.adapter->Detach(engineValid);
				st.adapter.reset();
			}
			if (st.onTimeLiveAlive)
			{
				st.onTimeLiveAlive->store(false, std::memory_order_release);
				st.onTimeLiveAlive.reset();
			}
			st.lane.DetachSkeletonHooks();   // X2: clear seal observer & external live-fill BEFORE clearing demand or destroying labelFill
			if (st.p8OwnerFillRegistered.load(std::memory_order_acquire))
			{
				st.p8OwnerFillRegistered.store(false, std::memory_order_release);
				bool anyOther = false;
				records_.ForEach([&](const void*, const std::shared_ptr<CameraHostRecord>& rec) {
					const std::shared_ptr<CameraHostState> other = std::atomic_load(&rec->state);
					if (other && other.get() != &st && other->p8OwnerFillRegistered.load(std::memory_order_acquire))
						anyOther = true;
				});
				if (!anyOther)
				{
					Skeleton::IExternalDemand* ownerDemand = st.demand ? st.demand : Skeleton::Demand();
					if (ownerDemand)
						ownerDemand->UnregisterOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu,
							VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP8CameraLabels));
				}
			}
			if (st.demand)
			{
				st.demand->ClearExternalDemand(st.host, &st);   // AHEAD FIT: the on-time P7 demand goes with the live parts
				st.demand = nullptr;
			}
			if (st.core)
			{
				st.core->AttachOnTime(VpSkeleton::LaneLeaseSource(), std::string());
				st.core->SetP2EpochSource(std::function<uint64_t()>());
				st.core->labelsProvider = nullptr;
				st.core->SetFactsProvider(nullptr);
				st.core->SetEngine(nullptr);
				st.core->DetachGraph();
			}
			st.onTimeLabelFill.reset();
			st.onTimeLabelProducer.reset();
			st.labelFill.reset();
			st.labelProducer.reset();
			st.lane.Clear();
			st.engine = nullptr;
			st.indicator.reset();
			st.builtGridW = 0;
			st.builtGridH = 0;
			st.liveBuilt = false;
			st.lastFieldNoted = 0;
			// D3 #9: preserve st.haveTiming / st.timing across ReleaseLive so persisted film-cadence lock survives
			// transient lane rebuilds; cleared only on full Teardown / OriginalPathway.
		}

		// Render thread, at Begin. True when the live parts exist for `engine` and `indicator`. The table is built at the first verified
		// field (its dimensions size the declarations); until then the status says "waiting for the first vector field".
		bool CameraExtension::EnsureLive(CameraHostState& st, const void* host, const std::shared_ptr<VpIndicator::Indicator>& indicator)
		{
			if (!st.active.load(std::memory_order_acquire) || !st.fitWanted || !st.core || !indicator || st.graphRefused)
				return false;
			VpMotion::IVectorEngine* engine = FindEngine(host);
			if (!engine)
			{
				if (st.liveBuilt)
					ReleaseLive(st);   // the engine went away under us (the renderer is being rebuilt): nothing may keep pointing at it
				st.engineProblem = "the vector engine of this renderer is not available; the camera fit and guided matching cannot attach "
					"(it exists only while the renderer's motion path is built)";
				return false;
			}
			st.engineProblem.clear();
			if (st.liveBuilt && st.engine == engine && st.indicator == indicator)
			{
				VpMotion::SeedField curSf;
				const uint64_t curLatest = engine->LatestVerifiedFieldSeq();
				if (!(curLatest != 0 && engine->CameraSeedFieldOf(curLatest, curSf) &&
					curSf.sourceGridW > 0 && curSf.sourceGridH > 0 &&
					(curSf.sourceGridW != st.builtGridW || curSf.sourceGridH != st.builtGridH)))
				{
					return true;
				}
				ReleaseLive(st);
			}
			if (st.liveBuilt)
				ReleaseLive(st);   // another engine, or another Indicator era: rebuild over the new ones

			// F21: Declare kP7CameraFit external demand before waiting for the first verified field so the
			// skeleton lane pushes IVectorEngine::SetCameraFitWanted(true) even when Temporal Detail and
			// fast objects are off (breaking the startup deadlock without enabling resync_event).
			if (st.aheadWanted && !st.demand)
			{
				Skeleton::IExternalDemand* demand = static_cast<Skeleton::IExternalDemand*>(
					Hub::ExtensionHub::Instance().Query(Skeleton::kExternalDemandQueryId));
				if (demand)
				{
					const bool wantOnTimeP8 = st.labelsWanted && st.gpu != nullptr;
					std::vector<VpSkeleton::ConsumerDecl> consumers;
					CameraLink::DeclareCameraConsumers(CameraLink::LiveCameraDemand(wantOnTimeP8 || SkeletonDeclaresP8()), consumers);
					// AUD03-P0-02 / AUD03-P2-06: retain on-time P7 (kSealLag=6 >= P9 kMaxCameraLead=2) and kCameraFitField storage.
					VpSkeleton::ConsumerDecl retention;
					retention.id = static_cast<uint16_t>(CameraLink::kCameraConsumerIdBase + CameraLink::kCameraConsumerCount);
					retention.name = "camera ahead retention";
					VpSkeleton::AddConsume(retention, VpSkeleton::kP7CameraFit, CameraLink::CameraLane::kSealLag);
					if (st.labelsWanted)
						VpSkeleton::AddConsume(retention, VpSkeleton::kCameraFitField, CameraLink::CameraLane::kSealLag);
					consumers.push_back(retention);
					std::vector<VpSkeleton::ProductId> outside = { VpSkeleton::kP7CameraFit, VpSkeleton::kCameraFitField };
					if (wantOnTimeP8 || BindP8Storage(SkeletonDeclaresP8(), demand, host, VpSkeleton::LaneLeaseSource()).publishedOutside)
						outside.push_back(VpSkeleton::kP8CameraLabels);   // G-A4: on-time P8 fill publishes/live-fills into the skeleton slot
					demand->SetExternalDemand(host, &st, consumers, outside);
					st.demand = demand;
				}
			}

			// F2: the fit's input is the optical-flow seed (its 16-px source grid sizes the declarations); never FieldOf.
			const uint64_t latest = engine->LatestVerifiedFieldSeq();
			VpMotion::SeedField sf;
			if (latest == 0)
				return false;
			if (!engine->CameraSeedFieldOf(latest, sf) || sf.sourceGridW <= 0 || sf.sourceGridH <= 0)   // P-NVOF-SPLIT: camera stream only
			{
				st.seedProblem = sf.absence == VpMotion::SeedAbsence::Skipped ? CameraLink::kSeedSkippedText : CameraLink::kSeedAbsentText;
				return false;
			}
			st.seedProblem.clear();
			const uint32_t width = static_cast<uint32_t>(sf.sourceGridW) * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			const uint32_t height = static_cast<uint32_t>(sf.sourceGridH) * static_cast<uint32_t>(VpMotion::SeedField::kSourceBlockSize);
			if (!st.lane.Build(width, height, st.labelsWanted, indicator))
			{
				if (st.demand)
				{
					st.demand->ClearExternalDemand(st.host, &st);
					st.demand = nullptr;
				}
				st.graphProblem = st.lane.Error();
				st.graphRefused = true;   // the same registry gives the same answer: shown, not retried every frame
				return false;
			}
			st.graphProblem.clear();

			CameraHostState* sp = &st;
			FrameAnalysis::Store* store = st.builtStore;
			VpIndicator::Indicator* ind = indicator.get();
			VpSkeleton::LaneLeaseSource fieldOnTime;   // the fit field product's bytes lease in the skeleton lane (set with the on-time target)
			st.core->SetEngine(engine);
			st.core->SetFactsProvider([sp, engine, store](const CameraLink::FieldCopy& f, CameraLink::PairDescription& d) {
				return DescribePair(*sp, *engine, store, f, d);
			});
			if (st.aheadWanted)
			{
				// AHEAD FIT: the ahead pair is COPIED on the render thread (FlowOf's contract, the epoch read around it); the camera worker
				// converts it at the native cell grid with the engine cell trust (the matcher's own consistency limit) and puts the record's
				// outputs on the seed's 16-px grid (the grid that sizes the camera graph). The on-time target is the skeleton lane (below).
				st.core->SetAheadSource([engine](uint64_t seq, float tol, CameraLink::AheadCopy& out) { return TakeAhead(*engine, seq, tol, out); },
					[sp, store](const CameraLink::FieldCopy& f, CameraLink::PairDescription& d) { return DescribeAhead(*sp, store, f, d); },
					[sp, store](CameraLink::AheadCopy& c) { AheadGlobal(c, store, sp ? sp->host : nullptr); });
				st.core->SetAheadGrid(sf.sourceGridW, sf.sourceGridH);
				st.core->SetP2EpochSource([engine]() { return engine->FieldEra(); });   // any thread (IVectorEngine::FieldEra)
				st.core->SetAheadConsistency(sf.consistencyPx);
				// G-A1: the on-time target is the skeleton lane's P7, reached through the skeleton's demand entry (Query, no module include):
				// the demand was declared above (F21); LeaseFor gives its current lease per use. No skeleton module / no lane: the lease is
				// empty and every frame is bridged, visibly (camera.ahead.no_target). P8 stays on the bridge (G-A4: not declared).
				if (st.demand)
				{
					Skeleton::IExternalDemand* demand = st.demand;
					st.core->AttachOnTime([demand, host]() { return demand->LeaseFor(host, VpSkeleton::kP7CameraFit); }, "skeleton lane");
					fieldOnTime = [demand, host]() { return demand->LeaseFor(host, VpSkeleton::kCameraFitField); };
				}
			}
			else
				st.core->SetAheadSource(CameraLink::AheadSource(), CameraLink::PairFactsProvider());
			if (st.lane.HasLabels() && st.gpu)
			{
				// P8 with CPU labels uploaded to a texture (camera_labels_gpu on: computed on the GPU instead).
				const CameraLink::LabelMode mode = CameraLink::ChooseLabelMode(st.cam.LabelsGpu(), false);
				st.labelProducer.reset(new CameraLink::CameraLabelProducer(nullptr, st.gpu, mode, st.lane.LabelRing(), st.lane.LabelLive()));
				// The fill holds the table through a lease (rebinds on a new generation), as it will hold the skeleton lane's after SK-W2.
				// M6 / M-02 (camera audit 2026-11-28): the fill's P8 storage follows the ONE declaration constant. While the skeleton does not
				// declare P8 (kSkeletonDeclaresP8 false: today) it is the lane bridge's table; the moment it does, the same constant binds the
				// fill to the skeleton's P8 lease, so the two storage authorities can never disagree.
				const P8StorageBinding p8Binding = BindP8Storage(SkeletonDeclaresP8(), st.demand, host, st.lane.Source(VpSkeleton::kP8CameraLabels));
				st.labelFill.reset(new CameraLink::CameraLabelFill(p8Binding.source, *st.core->Link(), *st.labelProducer));
				st.labelFill->SetAllowPublishedBridge(!p8Binding.publishedOutside);
				st.labelFill->SetFieldSource(st.lane.Source(VpSkeleton::kCameraFitField));   // the field product's storage: P8's only field read
				st.labelFill->SetP7Source(st.lane.Source(VpSkeleton::kP7CameraFit));         // P7's slot bytes: P8's only record read (no pool read)
				if (st.demand)
				{
					Skeleton::IExternalDemand* onTimeDemand = st.demand;
					st.labelFill->SetOnTimeSources(
						[onTimeDemand, host]() { return onTimeDemand->LeaseFor(host, VpSkeleton::kP7CameraFit); },
						fieldOnTime);
				}
				st.lane.SetLabelFill(st.labelFill.get());
				if (st.demand && st.aheadWanted)
				{
					Skeleton::IExternalDemand* onTimeDemand = st.demand;
					const VpSkeleton::LaneLease onTimeP8 = onTimeDemand->LeaseFor(host, VpSkeleton::kP8CameraLabels);
					const VpSkeleton::Node* onTimeNode = onTimeP8.table ? onTimeP8.table->NodeOf(VpSkeleton::kP8CameraLabels) : nullptr;
					const int onTimeRing = (onTimeNode && onTimeNode->ring > 0) ? static_cast<int>(onTimeNode->ring) : st.lane.LabelRing();
					const int onTimeLive = (onTimeNode && onTimeNode->livePool > 0) ? static_cast<int>(onTimeNode->livePool) : st.lane.LabelLive();
					st.onTimeLabelProducer.reset(new CameraLink::CameraLabelProducer(nullptr, st.gpu, mode, onTimeRing, onTimeLive));
					st.onTimeLabelFill.reset(new CameraLink::CameraLabelFill(
						[onTimeDemand, host]() { return onTimeDemand->LeaseFor(host, VpSkeleton::kP8CameraLabels); },
						*st.core->Link(), *st.onTimeLabelProducer));
					st.onTimeLabelFill->SetFieldSource(fieldOnTime);
					st.onTimeLabelFill->SetP7Source([onTimeDemand, host]() { return onTimeDemand->LeaseFor(host, VpSkeleton::kP7CameraFit); });
				}
				CameraLink::CameraLabelFill* fill = st.labelFill.get();
				CameraLink::CameraLabelFill* onTimeFill = st.onTimeLabelFill.get();
				st.core->labelsProvider = [fill, onTimeFill](uint64_t seq, CameraLink::CameraConsumer c, CameraLink::CameraLabelsView& out) {
					if (onTimeFill && onTimeFill->LabelsFor(seq, c, out))
						return true;
					return fill->LabelsFor(seq, c, out);
				};
			}
			if (st.guideWanted)
			{
				CameraLink::GuidanceSettings gs;
				gs.switches = st.cam.Measurement();
				CameraLink::GuidanceAdapterHooks hooks;
				// LOCK RULE: these run on the camera worker (the guide lane job): they read the store and the Indicator only, never
				// renderMutex and never anything that waits for the render thread.
				hooks.p4 = [sp, store, ind](uint64_t pair, CameraLink::PairContext& ctx) -> bool {
					bool cut = false, fade = false;
					if (ReadIdentityPicture(store, pair, nullptr) == FrameDescribed::Missing)
						return false;   // not described yet: the lane asks again, the live fill counts camera(N) as not ready in time
					if (!SceneFactsOf(*sp, pair, cut, fade))
						sp->sceneUnknown.fetch_add(1, std::memory_order_relaxed);
					ctx.ancientStamp = ind->StampOf(pair).ancient;
					ctx.cut = cut;
					ctx.fade = fade;
					ctx.nextPairSeconds = sp->periodSeconds.load(std::memory_order_relaxed);
					return true;
				};
				hooks.onRenderThread = [sp]() { return sp->renderThread.load(std::memory_order_relaxed) == std::this_thread::get_id(); };
				// The guide reads camera(N) from the P7 SLOT only (verdict, record, skip confirmation), never the pool. An on-time record is published
				// into the skeleton lane (the on-time target), a bridged one into the camera graph's own lane: with the ahead fit the primary source is
				// the on-time lease (per use, a rebuilt lane is followed) and the camera lane is the bridge fallback that names a bridged record.
				if (st.demand)
				{
					Skeleton::IExternalDemand* onTimeDemand = st.demand;
					hooks.p7 = [onTimeDemand, host]() { return onTimeDemand->LeaseFor(host, VpSkeleton::kP7CameraFit); };
					hooks.p7Bridge = st.lane.Source(VpSkeleton::kP7CameraFit);
				}
				else
					hooks.p7 = st.lane.Source(VpSkeleton::kP7CameraFit);
				st.adapter.reset(new CameraLink::CameraGuidanceAdapter(*st.core, gs, hooks));
				std::unique_ptr<CameraLink::IGuidanceCountsSource> counts;
				if (st.gpu)
					counts.reset(new CameraLink::GuidanceCountsRing(st.gpu));
				st.adapter->Attach(engine, std::move(counts));                                      // registers the ONE hook (switches are on)
			}
			// LEASE path (SK-W): the fit worker holds the table, the P7 bytes and the Indicator through an owned lease and rebinds when the
			// generation changes (a job stamped with an older one is refused: PublishOutcome::StaleLane). Until SK-W2 the source is the lag
			// bridge; then it becomes the skeleton lane's AnalysisLane::Lease(kP7CameraFit).
			st.core->SetFieldSources(st.lane.Source(VpSkeleton::kCameraFitField), fieldOnTime);   // the field product's storage (before AttachLane)
			st.core->AttachLane(st.lane.Source(VpSkeleton::kP7CameraFit));
			if (!st.core->Allocated())
			{
				st.graphProblem = "the camera link did not allocate its fit on the camera graph (no P7 node or the fit is not wanted)";
				st.graphRefused = true;
				st.engine = engine;   // so ReleaseLive's engine-facing steps run in the usual order
				ReleaseLive(st);
				return false;
			}
			if (st.demand)
			{
				st.lane.AttachSkeletonHooks(st.demand, host);   // X2: active camera only; inert (null / 0 callbacks) when camera_link == Off
				if (st.onTimeLabelFill)
				{
					std::shared_ptr<std::atomic<bool>> alive = std::make_shared<std::atomic<bool>>(true);
					st.onTimeLiveAlive = alive;
					CameraLink::CameraLabelFill* onTimeFill = st.onTimeLabelFill.get();
					st.demand->SetExternalLiveFill(host, [onTimeFill, alive](const VpSkeleton::Node& n, uint64_t seq, int liveIndex, VpAncestry::Header& hdr, uint32_t) -> bool {
						if (!alive->load(std::memory_order_acquire) || n.id != VpSkeleton::kP8CameraLabels)
							return false;
						return onTimeFill->FillLive(seq, liveIndex, hdr);
					});
				}
			}
			st.engine = engine;
			st.indicator = indicator;
			st.lastFieldNoted = latest;
			st.liveLabelsGpu = st.cam.LabelsGpu();
			st.liveFit = st.cam.ActiveProfileFit();
			st.builtGridW = sf.sourceGridW;
			st.builtGridH = sf.sourceGridH;
			if (st.haveTiming && st.core)
				st.core->SetTimingFacts(st.timing);
			st.liveBuilt = true;
			if (st.labelsWanted && st.gpu != nullptr)
			{
				Skeleton::IExternalDemand* ownerDemand = st.demand ? st.demand : Skeleton::Demand();
				if (ownerDemand)
				{
					CameraExtension* ext = this;
					VpSkeleton::OwnerFill fill = MakeCameraLabelsGpuOwnerFill(
						[ext](const void* reqHost, uint64_t seq, void*& resOut, uint32_t& wOut, uint32_t& hOut) -> bool {
							CameraLink::CameraLinkCore* core = ext->CoreOf(reqHost);
							if (!core)
								return false;
							CameraLink::CameraLabelsView view;
							if (!core->LabelsFor(seq, CameraLink::CameraConsumer::OcclusionFiller, view) ||
								!view.available || view.tex == nullptr)
								return false;
							resOut = const_cast<void*>(static_cast<const void*>(view.tex));
							wOut = static_cast<uint32_t>(view.gridW);
							hOut = static_cast<uint32_t>(view.gridH);
							return true;
						});
					using Reg = VpSkeleton::SkeletonMemo::Registration;
					const bool wasRegistered = st.p8OwnerFillRegistered.load(std::memory_order_acquire);
					const Reg reg = ownerDemand->ReplaceOwnerFill(VpSkeleton::kP8CameraLabels, VpSkeleton::AcquireForm::Gpu,
						VpSkeleton::SkeletonMemo::OwnerUnitOf(VpSkeleton::kP8CameraLabels), std::move(fill));
					const bool registered = (reg == Reg::Registered || reg == Reg::Replaced);
					st.p8OwnerFillRegistered.store(registered, std::memory_order_release);
					if (!registered)
					{
						DebugLog::Log("Camera: P8 GPU owner fill ReplaceOwnerFill refused (%s [%u]; wasRegistered=%d)",
							RegistrationName(reg), static_cast<unsigned>(reg), wasRegistered ? 1 : 0);
					}
				}
			}
			return true;
		}

		// Render thread, at Begin of a frame the resync drives. Everything the camera does per frame, in order: the engine's new fields are
		// noted, the timing latched, the lane publishes the input markers and seals the frame that left the window, the core runs its
		// frame start (seal observer, readback poll, field requests, fit jobs), the guidance adapter finishes the counts and pumps its lane job.
		void CameraExtension::DriveFrame(CameraHostState& st, const void* host, int64_t seqIn)
		{
			st.renderThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
			Resync::HostResync* resync = Resync::ResyncExtension::For(host);
			if (!st.core || !resync || seqIn <= 0)
				return;
			if (!resync->shadow.Driving())
			{
				if (st.fitWanted)
				{
					st.liveWait = "camera fit waits for resync_event: turn resync_event on";
					st.liveWaitIsFault = true;
				}
				st.seedProblem.clear();   // not judged while nothing drives the fit
				return;
			}
			st.liveWait.clear();
			st.liveWaitIsFault = false;
			const uint64_t seq = static_cast<uint64_t>(seqIn);
			CameraLink::FramePhaseFacts facts;
			facts.seq = seq;
			std::shared_ptr<VpIndicator::Indicator> indicator;
			if (VpSeal::FrameSeal* seal = Resync::ResyncExtension::SealFor(host))
				indicator = seal->Current();
			if (st.fitWanted && EnsureLive(st, host, indicator))
			{
				UpdateTiming(st, resync, st.builtStore, indicator, seq);
				// The engine's fields since the last frame (a cadence repeat has none): the seal of a frame without one is not a late fit.
				VpMotion::IVectorEngine* engine = st.engine;
				const uint64_t latest = engine->LatestVerifiedFieldSeq();
				if (latest < st.lastFieldNoted)
					st.lastFieldNoted = 0;   // the numbering restarted (a seek, a resync, a graph rebuild)
				const uint64_t first = latest > st.lastFieldNoted + 16 ? latest - 15 : st.lastFieldNoted + 1;
				for (uint64_t s = first; s <= latest && latest != 0; ++s)
				{
					VpMotion::SeedField sf;   // F2: a frame has a fit input only when its pair has a seed
					if (engine->CameraSeedFieldOf(s, sf))
						st.lane.NoteField(s);
				}
				{
					VpMotion::SeedField sf;
					if (latest != 0 && !engine->CameraSeedFieldOf(latest, sf))
						st.seedProblem = sf.absence == VpMotion::SeedAbsence::Skipped ? CameraLink::kSeedSkippedText : CameraLink::kSeedAbsentText;
					else if (latest != 0)
						st.seedProblem.clear();
				}
				st.lastFieldNoted = latest;
				CameraLink::CameraLane::Sealed sealed;
				if (!st.lane.OnFrame(seq, *indicator, sealed))
				{
					ReleaseLive(st);   // the sequence went backwards or jumped past the window: rebuild at the next frame
					st.core->OnFrameStart(facts);
					return;
				}
				facts.renderSeq = seq;   // AHEAD FIT: the frame starting now (its on-time seal); facts.seq is the bridge's sealed frame
				if (sealed.any)
				{
					facts.seq = sealed.seq;
					facts.p7SealedPublished = sealed.p7Published || !sealed.hadField;
				}
				st.core->OnFrameStart(facts);
				if (st.adapter)
				{
					// W1-C2a A3 (resync_event on only: DriveFrame returns above while not Driving): the epoch ApplyMotionInvalidate
					// consumes moved (resync, seek, gap, format or settings change): the guidance lane forgets its pass before this
					// frame's poll (CameraGuidanceAdapter::OnDiscontinuity). Off: the adapter is not driven here (today's path).
					const uint64_t era = engine->FieldEra();
					if (st.adapterEra != 0 && era != st.adapterEra)
						st.adapter->OnDiscontinuity();
					st.adapterEra = era;
					st.adapter->OnFrame();
				}
				if (st.labelFill)
					st.labelFill->OnFrameStart(st.lane.NextFloor(), engine->FieldEra());
				if (st.onTimeLabelFill)
					st.onTimeLabelFill->OnFrameStart(seq, engine->FieldEra());
				return;
			}
			if (st.fitWanted && st.engineProblem.empty() && st.graphProblem.empty() && st.seedProblem.empty())
				st.liveWait = "waiting for the first vector field from the engine";
			st.core->OnFrameStart(facts);   // not live (yet): the plain report-mode frame start (inert without a graph)
		}

		bool CameraExtension::CachedSettings(const void* host, SettingsCache& out) const
		{
			std::lock_guard<std::mutex> lock(cacheMutex_);
			const auto it = cache_.find(host);
			if (it == cache_.end())
				return false;
			out = it->second;
			return true;
		}

		void CameraExtension::StoreSettings(const void* host, const SettingsCache& cache)
		{
			std::lock_guard<std::mutex> lock(cacheMutex_);
			cache_[host] = cache;
		}

		void CameraExtension::NoteOriginalFlag(const void* host, int originalFlag)
		{
			std::lock_guard<std::mutex> lock(cacheMutex_);
			const auto it = cache_.find(host);
			if (it != cache_.end())
				it->second.originalFlag = originalFlag;
		}

		void CameraExtension::ClearCachedSettings(const void* host)
		{
			std::lock_guard<std::mutex> lock(cacheMutex_);
			cache_.erase(host);
		}

		void CameraExtension::Reconcile(const void* host, int originalFlag, pl_gpu gpu, const RE::AppliedVpvSections* sections,
			bool refreshFile)
		{
			std::shared_ptr<CameraHostRecord> rec = records_.Find(host);
			if (!gpu && rec)
				gpu = static_cast<pl_gpu>(rec->plGpu.load(std::memory_order_acquire));
			std::shared_ptr<CameraHostState> st = rec ? std::atomic_load(&rec->state) : nullptr;
			if (st && st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(host))
			{
				// A new renderer at the address of one that died without GpuReleased: its core's store is gone.
				// LOW-1: drop the recycled state's FrameSeal provider before tearing down so dead weak-ptr entries
				// never accumulate across startup / address-reuse cycles.
				if (st->sealHooked)
				{
					if (VpSeal::FrameSeal* seal = Resync::ResyncExtension::SealFor(host))
						seal->RemoveProvider(kName);
					st->sealHooked = false;
				}
				Teardown(st, false);
				if (rec)
					std::atomic_store(&rec->state, std::shared_ptr<CameraHostState>());
				ClearCachedSettings(host);   // CORE-3: nor are its settings (a new renderer at this address applies its own)
				st.reset();
			}
			SettingsCache cache;
			const bool fromCache = sections == nullptr && !refreshFile && CachedSettings(host, cache);
			if (sections)
			{
				cache.skeleton = Skeleton::ParseSection(sections->skeleton);
				cache.camera = ParseSection(sections->camera);
				StoreSettings(host, cache);
			}
			else if (!fromCache)
			{
				// VPV-FALLBACK camera-settings-file: no applied sections were delivered (tests, standalone): the file is read ONCE and
				// cached; later reconciles reuse it, so a later edit of the file is never applied except by the next SettingsApplied.
				DebugLog::Log("Camera: settings read from the configuration file (no applied sections delivered)");
				ConfigFile loadedConfig;
				std::string sidecarErr;
				bool configOk = false;
				if (loader_)
				{
					ConfigFile rawConfig;
					configOk = loader_(rawConfig) &&
						Vpv::SidecarConfig::LoadEffective(rawConfig, loadedConfig, nullptr, &sidecarErr);
				}
				else
				{
					configOk = Skeleton::LoadDefaultEffective(loadedConfig, &sidecarErr);
				}
				cache.skeleton = configOk ? Skeleton::Parse(loadedConfig) : Skeleton::Settings();
				// [vpv.camera] (K3): parsed from the same effective sidecar config.
				cache.camera = configOk ? Parse(loadedConfig) : CameraSettings();
				if (!configOk && !sidecarErr.empty())
					cache.problem = sidecarErr;
				StoreSettings(host, cache);
			}
			Skeleton::Settings s = cache.skeleton;
			CameraSettings cam = cache.camera;
			if (originalFlag >= 0)
			{
				s.originalPathway = originalFlag != 0;
				NoteOriginalFlag(host, originalFlag);
			}
			else if (fromCache && cache.originalFlag >= 0)
				s.originalPathway = cache.originalFlag != 0;   // the word it last gave at SettingsApplied
			if (!cache.problem.empty() && !s.originalPathway)
			{
				// VPV-FALLBACK vpv-sidecar-load: existing vpv.cfg load/parse error fails closed
				DebugLog::Log("Camera: vpv.cfg rejected (fail-closed): %s", cache.problem.c_str());
				s.cameraProblems.push_back(cache.problem);
			}
			cam.originalPathway = s.originalPathway;
			const bool linkWanted = s.CameraWanted();
			if (!linkWanted && !cam.Wanted())
			{
				if (st)
					Teardown(st, false);
				// An unreadable camera_link or [vpv.camera] key is shown, never ignored.
				StatusInput keyIn;
				keyIn.cam = cam;
				const std::vector<std::string> keyProblems = BuildStatus(keyIn).fallbacks;
				if (!s.originalPathway && (!s.cameraProblems.empty() || !keyProblems.empty()))
				{
					bool publishState = false;
					if (!st)
					{
						if (!rec)
							rec = RecordOf(host, true);
						if (!rec)
							return;
						st = std::make_shared<CameraHostState>(host);
						st->renderThread.store(rec->renderThread.load(std::memory_order_acquire), std::memory_order_release);
						publishState = true;
					}
					std::string problems;
					for (const std::string& p : s.cameraProblems)
						problems += (problems.empty() ? "" : "; ") + p;
					{
						std::lock_guard<std::mutex> lock(st->statusMutex);
						st->fallbackLines.clear();
						if (!problems.empty())
							st->fallbackLines.push_back("camera_link: " + problems);
						for (const std::string& p : keyProblems)
							st->fallbackLines.push_back(p);
					}
					st->reporting.store(true, std::memory_order_release);
					if (publishState)
						std::atomic_store(&rec->state, st);
				}
				return;
			}
			bool publishState = false;
			if (!st)
			{
				if (!rec)
					rec = RecordOf(host, true);
				if (!rec)
				{
					DebugLog::Log("Camera: host table full; camera_link stays off for this renderer");
					return;
				}
				st = std::make_shared<CameraHostState>(host);
				st->renderThread.store(rec->renderThread.load(std::memory_order_acquire), std::memory_order_release);
				publishState = true;
			}
			st->settings = s;
			st->cam = cam;
			st->dump = DumpRequested();
			st->problem.clear();
			// Camera live: what the keys ask for. The switches and consumers are inert unless camera_model is on (CameraSettings).
			const bool fitWanted = linkWanted && cam.ModelWanted();
			const bool guideRequested = fitWanted && cam.Measurement().Any();
			const bool guideWanted = guideRequested && !guidanceLocked_;   // unlocked: the d = 0 rule and the governor apply (the lock is a test seam)
			st->guideLocked = guideRequested && guidanceLocked_;
			// Labels are built only when a P8-label consumer, overlay, or explicit GPU labels switch asks for them (SLICE7-H-01).
			const bool labelsWanted = fitWanted && (cam.Overlay() != OverlayMode::Off || cam.Use().LabelsWiredAny() || cam.LabelsGpu());
			// Audit F2: a deterministic run takes ONE path, the seed fit through the lag bridge. The flag is the lane's
			// (analysis_lane_deterministic = on; auto follows the host's deterministic run, which the skeleton passes as false): then no ahead
			// fit and no skeleton demand. Shown, never silent.
			const bool deterministic = s.lane.deterministic == VpSkeleton::LaneSettings::Det::On;
			const bool aheadWanted = fitWanted && cam.AheadFit() && !deterministic;
			st->aheadDeterministic = fitWanted && cam.AheadFit() && deterministic;
			if ((st->liveBuilt || st->demand) && (st->fitWanted != fitWanted || st->guideWanted != guideWanted || st->labelsWanted != labelsWanted ||
				st->aheadWanted != aheadWanted || st->gpu != gpu || st->liveLabelsGpu != cam.LabelsGpu() || !(st->liveFit == cam.ActiveProfileFit())))
				ReleaseLive(*st);   // rebuilt at the next frame over the new wants (also withdraws hoisted F21 demand)
			st->fitWanted = fitWanted;
			st->guideWanted = guideWanted;
			st->labelsWanted = labelsWanted;
			st->aheadWanted = aheadWanted;
			st->gpu = gpu;
			st->graphRefused = false;
			if (!fitWanted)
			{
				st->engineProblem.clear();
				st->graphProblem.clear();
			}
			FrameAnalysis::Store* store = linkWanted ? VpFrameAnalysis::SourceFrameTap::StoreFor(host) : nullptr;
			if (st->core && (!linkWanted || st->builtStore != store))
			{
				ReleaseLive(*st);   // the adapter and the table refer to the core and the store: they go first
				if (st->dumpWriter)
					st->core->SetDump(nullptr);
				st->core->OnGpuReleased();
				std::unique_ptr<CameraLink::CameraLinkCore> oldCore;
				{
					std::lock_guard<std::mutex> lk(st->coreHookMutex);
					oldCore = std::move(st->core);
				}
				oldCore.reset();   // camera_link went off, or built over a store that is gone or replaced
				st->builtStore = nullptr;
			}
			if (linkWanted && !st->core)
			{
				if (!store)
					st->problem = "no frame analysis store for this renderer (the renderer does not register one); the camera link cannot report";
				else
				{
					std::unique_ptr<CameraLink::CameraLinkCore> freshCore(new CameraLink::CameraLinkCore(*store));
					{
						std::lock_guard<std::mutex> lk(st->coreHookMutex);
						st->core = std::move(freshCore);
					}
					st->builtStore = store;
				}
			}
			if (st->core)
			{
				// p7Wanted only with camera_model on: then the fit exists once the engine has a field (EnsureLive), else nothing is allocated.
				CameraLink::CameraLinkSettings settings;
				settings.p7Wanted = fitWanted;
				settings.aheadFit = aheadWanted;
				settings.fit.cpuLabels = !cam.LabelsGpu();
				// camera_fit_*: the fitter refinements, default off; shown on the status line while on.
				const Vpv::Camera::FitSwitches fs = cam.ActiveProfileFit();
				settings.fit.waterBlockExclude = fs.waterExclude;
				settings.fit.dynTexture = fs.dynTexture;
				settings.fit.staticCamera = fs.staticCamera;
				st->core->OnSettings(settings);
				if (st->adapter)
				{
					CameraLink::GuidanceSettings gs;
					gs.switches = cam.Measurement();
					st->adapter->SetSettings(gs);
				}
			}
			if (st->core && gpu)
				st->core->OnGpuCreated(gpu);
			// K3: the dump writer exists only when VP_CAMERA_DUMP names a directory and a core can feed it.
			ReconcileDump(*st, cam);
			// The reader of the camera fit on the Indicator: registered through the one shared seal, once per renderer.
			if (linkWanted && !st->sealHooked)
			{
				if (VpSeal::FrameSeal* seal = Resync::ResyncExtension::SealFor(host))
				{
					const std::weak_ptr<CameraHostState> weak = st;
					seal->AddProvider(kName, [weak](const std::shared_ptr<VpIndicator::Indicator>& ind) {
						if (const std::shared_ptr<CameraHostState> s2 = weak.lock())
						{
							if (!ind)
								return;
							// Register a host-state-bound reader (never raw CameraLinkCore*): survives live
							// camera_link report -> off -> report toggles within the same Indicator era with
							// zero UAF and zero rejected late readers.
							CameraLink::CameraReaderHooks h;
							h.reset = [weak]() {
								if (const std::shared_ptr<CameraHostState> live = weak.lock())
								{
									std::lock_guard<std::mutex> lk(live->coreHookMutex);
									if (live->core)
										live->core->OnIndicatorReset();
								}
							};
							h.relatchTiming = [weak]() {
								if (const std::shared_ptr<CameraHostState> live = weak.lock())
								{
									std::lock_guard<std::mutex> lk(live->coreHookMutex);
									if (live->core)
										live->core->OnIndicatorRelatchTiming();
								}
							};
							CameraLink::RegisterCameraReader(*ind, "camera-fit", std::move(h));
						}
					});
					st->sealHooked = true;
				}
				else if (st->problem.empty())
					st->problem = "no resync seal for this renderer (resync_event=on required); the camera link cannot report";
			}
			Refresh(*st);
			st->active.store(true, std::memory_order_release);
			if (publishState && rec)
				std::atomic_store(&rec->state, st);   // BLKR-1: publish only after all fields, core, FrameSeal, and initial status are ready
		}

		void CameraExtension::Teardown(const std::shared_ptr<CameraHostState>& st, bool releaseSlot)
		{
			if (!st)
				return;
			st->active.store(false, std::memory_order_release);
			st->reporting.store(false, std::memory_order_release);
			ReleaseLive(*st);   // adapter (hook off the engine first), core worker, table, GPU objects: before the core goes
			st->haveTiming = false;
			st->timing = CameraLink::TimingFacts();
			st->periodSeconds.store(0.0, std::memory_order_relaxed);
			if (st->core)
				st->core->SetDump(nullptr);
			st->dumpWriter.reset();   // joins the writer (K3); a thread never outlives the host state
			if (st->core)
			{
				st->core->OnGpuReleased();
				std::unique_ptr<CameraLink::CameraLinkCore> oldCore;
				{
					std::lock_guard<std::mutex> lk(st->coreHookMutex);
					oldCore = std::move(st->core);
				}
				oldCore.reset();   // no thread exists in report mode; the core stops its own worker if one ever did
			}
			if (releaseSlot && st->sealHooked)
			{
				// CB-C-3 parity with SkeletonModule: drop this GPU cycle's provider from FrameSeal so
				// repeated device-recreate cycles do not accumulate dead weak-ptr providers.
				if (VpSeal::FrameSeal* seal = Resync::ResyncExtension::SealFor(st->host))
					seal->RemoveProvider(kName);
				st->sealHooked = false;
			}
			{
				std::lock_guard<std::mutex> lock(st->statusMutex);
				st->fallbackLines.clear();
				st->lines.clear();
				st->fullText.clear();
			}
			if (releaseSlot)
				if (const std::shared_ptr<CameraHostRecord> rec = records_.Find(st->host))
					std::atomic_store(&rec->state, std::shared_ptr<CameraHostState>());
		}

		void CameraExtension::DrainPendingReconcile(const void* host)
		{
			if (!host)
				return;
			const std::shared_ptr<CameraHostRecord> rec = records_.Find(host);
			if (!rec || !rec->pendingReconcileFlag.load(std::memory_order_acquire))
				return;
			CameraHostRecord::PendingSettingsReconcile pending;
			{
				std::lock_guard<std::mutex> lock(rec->pendingReconcileMutex);
				if (!rec->pendingReconcile.pending)
				{
					rec->pendingReconcileFlag.store(false, std::memory_order_release);
					return;
				}
				pending = std::move(rec->pendingReconcile);
				rec->pendingReconcile = CameraHostRecord::PendingSettingsReconcile();
				rec->pendingReconcileFlag.store(false, std::memory_order_release);
			}
			RE::AppliedVpvSections ownedSections;
			if (pending.hasSections)
			{
				ownedSections.skeleton = pending.hasSkeleton ? &pending.skeletonValues : nullptr;
				ownedSections.camera = pending.hasCamera ? &pending.cameraValues : nullptr;
			}
			Reconcile(host, pending.originalFlag, nullptr,
				pending.hasSections ? &ownedSections : nullptr, pending.refreshFile);
		}

		bool CameraExtension::OnFrame(RE::FrameContext& c)
		{
			if (c.phase == RE::FramePhase::Entrance)
			{
				RecordRenderThread(c.host);
				DrainPendingReconcile(c.host);
				return false;
			}
			if (c.phase != RE::FramePhase::Begin && c.phase != RE::FramePhase::AfterRender)
				return false;
			RecordRenderThread(c.host);
			DrainPendingReconcile(c.host);
			const std::shared_ptr<CameraHostState> st = StateOf(c.host);
			if (!st || !st->active.load(std::memory_order_acquire) || c.seq <= 0)
				return false;
			const uint64_t epoch = VpFrameAnalysis::SourceFrameTap::Epoch();
			if (epoch != st->seenEpoch)
			{
				st->seenEpoch = epoch;
				if (st->ownerGen != VpFrameAnalysis::SourceFrameTap::Generation(c.host) ||
					(st->settings.CameraWanted() && st->builtStore != VpFrameAnalysis::SourceFrameTap::StoreFor(c.host)))
				{
					Reconcile(c.host, -1, nullptr);   // stale core: rebuild over the current store (or say there is none)
					return false;
				}
			}
			if (c.phase == RE::FramePhase::Begin)
			{
				if (c.seq > 0 && st->lastBeginSeq == c.seq)
					return false;   // W23-BLOCKER1: cadenceRepeat does not double-count Begin
				st->lastBeginSeq = c.seq;
				++st->frames;
				DriveFrame(*st, c.host, c.seq);
				Refresh(*st);
			}
			else if (st->core)
			{
				const RE::DrawJob* job = RE::PayloadOf<RE::DrawJob>(c);
				const bool runGap = !job || (job->rendered && c.seq > 0 && st->lastAfterRenderSeq != static_cast<uint64_t>(c.seq));
				if (runGap)
				{
					if (c.seq > 0)
						st->lastAfterRenderSeq = static_cast<uint64_t>(c.seq);
					st->core->OnPostSubmitGap();
					if (st->labelFill && st->liveBuilt)
					{
						VpSkeleton::IGapWork* gap = st->labelFill->GapWork();
						if (gap->HasWork())
							gap->RunChunk(0);   // P8 in the post-submit gap, before the seal (one chunk: the upload of one frame's labels)
					}
				}
			}
			return false;   // reporting only: never a take-over, never feeds a consumer
		}

		// Render thread: the cached text the other threads read.
		void CameraExtension::Refresh(CameraHostState& st)
		{
			const bool due = st.frames <= kEarlyRefreshFrames || st.frames % kRefreshEvery == 1;
			if (!due && !st.dump)
				return;
			std::vector<std::string> lines;
			std::vector<std::string> fb;
			auto addDecision = [&fb](const FallbackCatalog::Decision& d) {
				if (d.engaged)
					fb.push_back(d.id + ": " + d.reason);
			};
			addDecision(FallbackCatalog::CameraLinkReport(st.problem));
			std::string problems;
			for (const std::string& p : st.settings.cameraProblems)
				problems += (problems.empty() ? "" : "; ") + p;
			if (!problems.empty())
				fb.push_back("camera_link: " + problems);
			const unsigned long long faults = Faults().load(std::memory_order_relaxed);
			if (faults != 0)
				fb.push_back("camera_fault: " + std::to_string(faults) + " camera callback exception(s) contained");
			const bool linkWanted = st.settings.CameraWanted();
			if (st.core)
			{
				lines.push_back(kReportLine);
				st.core->CollectStatus(lines);   // empty while the fit is not wanted
				for (const FallbackCatalog::Decision& d : st.core->CollectDecisions())
					addDecision(d);
			}
			else if (linkWanted)
				lines.push_back("camera: report mode unavailable (" + (st.problem.empty() ? std::string("starting") : st.problem) + ")");

			// Camera live: what cannot attach is shown, never silent (Fallbacks); guidance state through the skeleton's status path.
			if (st.fitWanted)
			{
				// The camera follows vector_demand (CP-C3): with the motion engine switched off it has no vectors to fit. Read from the engine's own
				// state (no Config key, no host hook). A status line, like every engine-off notice (a setting, not a fault).
				VpMotion::IVectorEngine* stateEngine = st.engineProblem.empty() ? FindEngine(st.host) : nullptr;
				const bool engineOffByDemand = stateEngine && stateEngine->State().Has(VectorDemand::MotionEngineReason::VectorDemandOff);
				if (engineOffByDemand)
					lines.push_back(kEngineOffText);
				if (!st.engineProblem.empty())
					fb.push_back("camera_engine: " + st.engineProblem);
				else if (!engineOffByDemand && !st.liveWait.empty())   // engine off by setting: the wait would be misleading (kEngineOffText says why)
				{
					// With every camera default off, a camera that is on was turned on explicitly: a missing resync_event is a visible
					// fallback entry (Fallbacks, Ctrl+I, Config status, Ctrl+Alt+D), not a plain status line. "Waiting for the first field" is a state.
					if (st.liveWaitIsFault)
						fb.push_back("camera_fit: " + st.liveWait);
					else
						lines.push_back("camera: " + st.liveWait + "; no fit yet");
				}
				if (st.engineProblem.empty() && !st.seedProblem.empty())
					fb.push_back("camera_fit: " + st.seedProblem);
				if (!st.graphProblem.empty())
					fb.push_back("camera_graph: " + st.graphProblem);
				if (st.liveBuilt && st.lane.MarkerFailures() != 0)
					fb.push_back("camera_graph: " + std::to_string(st.lane.MarkerFailures()) + " input marker(s) could not be published (an input slot "
						"was missing); those frames get no fit");
				if (st.liveBuilt)
				{
					// Standing state, never log-only (Ctrl+I and Fallbacks): P7 / P8 live in the camera's private lag bridge, not in the skeleton
					// slots, until SK-W2 seals them at N + lag in the skeleton lane (link/README.md "Lag bridge until SK-W2").
					const std::string bridge = std::string(kLagBridgeId) + ": " + LagBridgeText();
					lines.push_back("camera: " + LagBridgeText());
					fb.push_back(bridge);
				}
				if (!st.gpu)
					fb.push_back("camera_gpu: no render device for this renderer; the fit cannot read the engine's fields back");
				if (st.aheadDeterministic)
					lines.push_back(CameraLink::kAheadDeterministicText);
				if (st.guideLocked)
				{
					lines.push_back(std::string("camera: ") + kGuidanceLockedText);
					fb.push_back(std::string("camera_guidance: ") + kGuidanceLockedText);
					if (!st.aheadWanted)
						lines.push_back(std::string("camera: ") + kGuidanceNeedsAheadText);
				}
				if (st.guideWanted && !engineOffByDemand)   // engine off by setting: a status line only (register row 3), never a fallback entry
				{
					// d = 0 (refs 93-prep-cam-d0): guidance needs camera(N) ON TIME. Where that can never happen it is structural, named once
					// here, not per pair: no ahead fit (off, or a deterministic run's bridge path), or no on-time target (no skeleton lane).
					const char* cause = CameraLink::GuidanceStructuralCause(st.aheadWanted, st.aheadDeterministic, st.liveBuilt, st.demand != nullptr);
					if (cause)
						fb.push_back(CameraLink::GuidanceUnguidedLine(cause));
				}
				// P8's fill counters, including the fit-field read misses (missing / stamp mismatch / unreadable): on every surface the
				// camera-fit counters reach (Ctrl+I, status, Ctrl+Alt+D), never counted silently. Atomics; read on the status path only.
				if (st.labelFill && st.liveBuilt)
					lines.push_back(CameraLink::LabelFillStatusLine(st.labelFill->Counters()));
				if (st.adapter)
				{
					st.adapter->CollectStatus(lines);
					for (const FallbackCatalog::Decision& d : st.adapter->CollectDecisions())
						addDecision(d);
				}
				const unsigned long long unknown = st.sceneUnknown.load(std::memory_order_relaxed);
				if (unknown != 0)
					fb.push_back("camera_scene: " + std::to_string(unknown) + " pair(s) described without a scene record (cut / fade / flash not "
						"known there; flash has no producer yet)");
			}

			// K3: the camera model's own state ([vpv.camera] keys, the fit, the dump), one builder for every surface.
			StatusInput in;
			in.cam = st.cam;
			in.linkReport = linkWanted;
			in.coreAlive = st.core != nullptr;
			in.engineAvailable = st.core && st.core->Allocated();
			in.linkProblem = st.problem;
			if (st.core)
			{
				in.fit = st.core->LastFit();
				const CameraLink::FitCounters& n = st.core->Counters();
				in.fitted = n.fitted.load(std::memory_order_relaxed);
				in.published = n.published.load(std::memory_order_relaxed);
				in.late = n.late.load(std::memory_order_relaxed);
			}
			if (st.dumpWriter)
			{
				in.dumpOn = true;
				in.dumpDirectory = st.dumpWriter->ClipDirectory();
				in.dump = st.dumpWriter->Stats();
			}
			const StatusText k3 = BuildStatus(in);
			for (const std::string& l : k3.lines)
				lines.push_back(l);
			for (const std::string& l : k3.fallbacks)
				fb.push_back(l);

			if (st.dump)
			{
				const auto now = std::chrono::steady_clock::now();
				if (!st.haveDump || now - st.lastDump >= std::chrono::seconds(1))
				{
					st.haveDump = true;
					st.lastDump = now;
					for (const std::string& l : lines)
						DebugLog::Log("%s", l.c_str());
					for (const std::string& l : fb)
						DebugLog::Log("%s", l.c_str());
				}
			}

			std::string text;
			for (const std::string& l : lines)
				text += (text.empty() ? "" : "\n") + l;
			for (const std::string& l : k3.detail)   // Ctrl+Alt+D only
				text += (text.empty() ? "" : "\n") + l;
			for (const std::string& l : fb)
				text += "\n" + l;
			std::lock_guard<std::mutex> lock(st.statusMutex);
			st.lines.swap(lines);
			st.fallbackLines.swap(fb);
			st.fullText.swap(text);
		}

		void CameraExtension::OnStatus(const RE::Context& ctx, RE::StatusKind kind, std::vector<std::string>& out, const char* worker, const char*)
		{
			if (kind == RE::StatusKind::WorkerFault)
			{
				if (worker && std::strcmp(worker, kName) == 0)
					Faults().fetch_add(1, std::memory_order_relaxed);
				return;
			}
			if (kind == RE::StatusKind::WorkerOk)
				return;
			if (ctx.host != nullptr && Hub::ExtensionHub::Instance().OriginalPathway(ctx.host))
				return;
			const std::shared_ptr<CameraHostState> st = StateOf(ctx.host);
			if (!st)
				return;
			const bool active = st->active.load(std::memory_order_acquire);
			if (!active && !st->reporting.load(std::memory_order_acquire))
				return;
			std::lock_guard<std::mutex> lock(st->statusMutex);
			if (kind == RE::StatusKind::Lines)
			{
				if (!active)
					return;
				// "camera: text" becomes the key=value row the status page shows: "camera=text".
				const std::string prefix = "camera: ";
				for (const std::string& l : st->lines)
					out.push_back(l.compare(0, prefix.size(), prefix) == 0 ? std::string(kLineKey) + "=" + l.substr(prefix.size()) : l);
			}
			else
			{
				for (const std::string& l : st->fallbackLines)
					out.push_back(l);
			}
		}

		bool CameraExtension::OnCommand(const RE::Context& ctx, const char* module, const char* command, std::string& reply)
		{
			if (!module || !command || std::strcmp(module, kName) != 0 || std::strcmp(command, "status") != 0)
				return false;
			const std::shared_ptr<CameraHostState> st = StateOf(ctx.host);
			if (!st || !st->active.load(std::memory_order_acquire))
			{
				reply = "camera: off (camera_link = off and no [vpv.camera] key set, or the Original pathway)";
				return true;
			}
			std::lock_guard<std::mutex> lock(st->statusMutex);
			reply = st->fullText.empty() ? std::string("camera: starting") : st->fullText;
			return true;
		}

		void RegisterCameraExtension()
		{
			static bool registered = false;
			if (registered)
				return;
			registered = true;
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(new CameraExtension()));
		}
	}
}
