// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// CC slice 12 step 12.1 (refs/112 P2 interim; A20-CC ruling L2, 2026-11-21): the VP-V member-FUNCTION declarations of
// LibplaceboVideoRenderer::Impl, moved VERBATIM out of LibplaceboVideoRenderer.cpp (each line keeps its original text and
// tag, so the census can still name every declaration). This is an Impl-extension FRAGMENT, not a header: it is included
// exactly ONCE, by one `// VPV-HOOK S8` line inside the Impl struct body near its end, where every nested type these
// declarations name (EarlyTake, OwnedEntrance, DejudderPlaneUpload, ...) is already declared. No other translation unit may
// include it. Only declarations live here: no data members (member order and construction order are unchanged) and no
// bodies (the bodies stay in the .inl files included after Impl). Declaring a member function later in the class body does
// not change any call: every caller is a member-function body, a default member initializer or a nested-class body, all
// complete-class contexts.
// Tracked follow-up (CC-2, not a 102b row): each group becomes free functions over Vpv::HostAccess (refs/112 P2 end state)
// and this fragment shrinks to nothing.
// Lines moved to this fragment at 12.1: 115 non-blank source lines verbatim (ReportRenderErrors() went back: a test pins
// its declaration in Impl); 65 carried a VPV-HOOK tag, 15 of them were counted by the Bill hook-LINE metric (lines ending in
// `// VPV-HOOK`). Bill's file gains the one counted include line.

// ---- P10 input/capture (bodies: VP-V/modules/input/capture/CaptureImpl.inl)
	bool EarlyRequested() const;   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	bool EarlyActive() const;   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// Render thread, each raw frame: the pool open when wanted (closed when not).
	// Efficiency audit 2026-10-24 #3: the decision is EarlyUploadPolicy's (VRAM guard by need,
	// re-checked every 5 s while closed); a guard refusal is listed under "Fallbacks engaged".
	void SyncEarlyUpload(size_t frameBytes);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// Render thread: the early-uploaded texture of a payload (with its GPU wait
	// queued), or nullptr (the unpack uploads from the frame).
	// late: the render uploads because the early upload had not started; waitedMs: time blocked on
	// a running conversion-thread upload (timed apart from the unpack submit).
	pl_tex EarlyTexture(const QueuedFrame::ConvertedPayload& payload, EarlyUpload::Slot*& slot, EarlyTake* take = nullptr);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// The upload timers of one raw payload (efficiency timers T4), the wait booked apart.
	void BookUploadTimers(pl_tex early, const EarlyTake& take, double startMs);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	void CaptureApplySettings();   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	void CaptureReleaseGpu();   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	bool CaptureConvert(RendererExtension::ConvertContext& cc);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	void CaptureAfterPublish(RendererExtension::PublishView& pv);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	bool UnpackRgbPayload(const QueuedFrame::ConvertedPayload& payload, int width, int height, bool bt2020, pl_tex& rgb, pl_tex& luma);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// dv_tunnel_gpu_unpack: the CPU unpack of a tunnel picture handed on raw
	// whose GPU unpack failed (the formatter's rows, single-threaded), into
	// pixels in its P216 layout; false when the formatter no longer has the
	// frame's geometry.
	bool UnpackDolbyVisionOnCpu(const QueuedFrame::ConvertedPayload& payload, int width, int height, std::vector<BYTE>& pixels);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// dv_tunnel_gpu_unpack: a Dolby Vision tunnel picture's planes (the CPU
	// formatter's, exactly) unpacked on the GPU, or false (and the session back
	// to the CPU unpack, with the fallback shown: Ctrl+I line, one-time notice, Config status) when it fails.
	bool UnpackDolbyVisionPayload(const QueuedFrame::ConvertedPayload& payload, int width, int height, pl_tex (&planes)[2],   // VPV-HOOK
		bool sessionFallback);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK
	// The planes of a raw payload: the GPU unpack, or false (and the session
	// back to the CPU path) when it fails.
	bool UnpackRawPayload(const QueuedFrame::ConvertedPayload& payload, int width, int height, pl_tex (&planes)[2],   // VPV-HOOK
		bool sessionFallback = true);   // P10: defined in VP-V/modules/input/capture/CaptureImpl.inl   // VPV-HOOK

// ---- P4 e/g, P4-5 entrance (bodies: VP-V/segments/EntranceHostMembers.inl, EntrancePlanner.inl)
	void DrainEntranceBeforeRender();   // VPV-HOOK P4-5: defined in VP-V/segments/EntranceHostMembers.inl
	void PlanEntrance(pl_frame& renderImage, pl_frame& target, const pl_frame& image, uint64_t sourceSequence, double captureRateHz, double nominalSourceRateHz, const VideoState& state);   // VPV-HOOK P4 e: defined in VP-V/segments/EntrancePlanner.inl
	void ResetEntrancePlan();   // VPV-HOOK P4 e: defined in VP-V/segments/EntrancePlanner.inl (the Original switch hands the planner outputs back to native)
	bool DrawFrame(const pl_frame& source, const pl_frame& destination, pl_render_params& parameters, const pl_frame& image, uint64_t sourceSequence, uint64_t nextSourceSequence, bool cadenceRepeat, const pl_render_errors& renderErrors, const TemporalHistoryPolicy::Decision& temporalEntrance, bool extendedRangeRelabelled);   // VPV-HOOK P4 g: defined in VP-V/segments/EntranceHostMembers.inl
	bool EntranceOnceSnapshotFor(uint64_t aSequence) const;   // VPV-HOOK P4 g: defined in VP-V/segments/EntranceHostMembers.inl
	bool EntranceOnceFieldAhead(uint64_t aSequence, uint64_t bSequence, std::string& why);   // VPV-HOOK P4-5: defined in VP-V/segments/EntranceHostMembers.inl
	bool DejudderLiveFieldFor(uint64_t sequence) const;   // VPV-HOOK P4 g: defined in VP-V/segments/EntranceHostMembers.inl
	// B3 for the timeline's picture between frames (interpolation, hiccup gap pairs): interpolated
	// from the processed A and B. True: `frame` is the picture (no further entrance stages).
	bool EntranceOncePhasePicture(const pl_frame& source, uint64_t sequence, uint64_t nextSequence, const pl_frame* image, pl_frame& frame, const OwnedEntrance** heldA = nullptr);   // VPV-HOOK P4-5: defined in VP-V/segments/EntranceHostMembers.inl
	// B3 for a de-judder extra on the source path (the warp, or Stage A interpolation): the
	// processed A (and B). False: today's path (the raw planes, then the per-picture stages).
	bool EntranceOnceExtra(const pl_frame& image, uint64_t sequence, uint64_t nextSequence, bool interpolating, const Dejudder::Planes& a, Dejudder::Planes& processedA, Dejudder::Planes& processedB, const pl_frame*& processedFrame);   // VPV-HOOK P4-5: defined in VP-V/segments/EntranceHostMembers.inl
	// Hunt 3 F1: the crossfade mixed in the output signal domain (CrossfadeMix.h): `from` (the
	// path being left) rendered with the picture-stage hooks and captured at PRE_OUTPUT, then
	// `to` rendered with the mix hook right after the extended-range late restore. BTB/WTW are
	// carried exactly (no linear-light clamp), the late restore runs once per path before the
	// mix. False (nothing shown yet): the caller falls back to libplacebo's frame mixer.
	bool RenderCrossfadeMix(const pl_frame& from, const pl_frame& to, const pl_frame& destination, const pl_render_params& parameters, const pl_color_space* historyColor, double weight);   // VPV-HOOK P4-5: defined in VP-V/segments/EntranceHostMembers.inl

// ---- M2 P5b-4/5/6 phase timeline (bodies: VP-V/modules/motion/consumers/PhaseTimeline.inl)
	// The raw interpolation into vpPhasePlanes (today's path; B3's fallback).
	bool RunVpPhaseInterpolation();   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	// The display rate the timeline schedules at: measured when known, else the monitor's.
	// Bug hunt 2026-10-17 (timing_continuity_fixes): the last good measurement is held
	// while a cadence reset zeroes it (DisplayRateHold); the monitor's rate only when
	// nothing was measured since start or a mode change. Render thread.
	double TimelineDisplayHz() const;   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	// The timeline presents while the interpolation policy interpolates (the last
	// decision; a change takes effect from the next frame), never in low latency.
	bool VpTimelineWanted() const;   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	// The picture at vpOutputPhase between A (the uploaded planes) and B (the next
	// frame's planes, uploaded for the estimate), into vpPhasePlanes. With the pair's
	// vectors valid: the interpolator; without (an invalidation, no estimate): its
	// no-vector fallback (hold the nearest frame, or blend); B missing: A (hold).
	void PrepareVpPhasePicture(uint64_t sourceSequence, uint64_t nextSourceSequence, bool lossless422, bool fullRange);   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	bool VpStageBFrame(uint64_t sourceSequence, uint64_t nextSourceSequence, bool phaseUploadable, bool lossless422Upload,
		bool fullRange);   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	template<class AsADone> bool DrawVpPhasePicture(const pl_frame& source, const pl_frame& image, pl_frame& frame,
		uint64_t sourceSequence, uint64_t nextSourceSequence, bool& entranceOnceDone, bool& bAlreadyA, const AsADone& bAsADone);   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	MotionConfig::Settings ResolveMotionEngine(bool fileMotionOff);   // VPV-HOOK M2 P5b-5: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	bool PlanVpOutputs(RendererExtension::OutputPlan& plan);   // VPV-HOOK M2 P5b-5: R10 PlanOutputs (PhaseTimeline.inl)
	void NoteTimelinePlanned(bool planned);   // VPV-HOOK M2 P5b-5: no stale timeline flags without a plan (PhaseTimeline.inl)
	void RegisterDejudderCacheFrame(const pl_frame& target, const pl_frame& renderImage, const SubtitleCutPasteGeometry& relocatedSubtitle,   // VPV-HOOK M2 P5b-6
		bool subtitleCompositionSucceeded, bool nlsSubmitted, bool cadenceRepeat, uint64_t sourceSequence);   // defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	// A picture between frames is drawn for this image: Stage B's picture is ready and the
	// image renders A's own planes (a subtitle-composed picture keeps A and its A-aligned
	// consumers: the residual hold motion, the grain field, the occlusion mask).
	bool VpPhaseDrawn(const pl_frame& image) const;   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	void LogVpTimeline(const char* what);   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	void PublishDejudderStatus(bool force = false);   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl
	void ReleaseDejudder();   // VPV-HOOK M2 P5b-4: defined in VP-V/modules/motion/consumers/PhaseTimeline.inl

// ---- W2-C8 dither vectors (body: VP-V/modules/motion/estimation/DitherVectorSourceHost.inl)
	// The sigma-delta's vectors on a frame whose extras do not run (W2-C8): defined in VP-V/modules/motion/estimation/DitherVectorSourceHost.inl.
	void BuildSigmaDeltaVectorsWithoutExtras(uint64_t, uint64_t);   // (source sequence, next source sequence)

// ---- P4-2 / P4-4 / P4 f core segments (bodies: VP-V/segments/CoreSegments.inl)
	void OrderFrameSlotHooks();   // VPV-HOOK P4-2: defined in VP-V/segments/CoreSegments.inl
	// ReportRenderErrors() stays declared in Impl in Bill's file: EntranceHookTests pins "the declaration stays in Impl".
	void CollectFrameHooks(pl_frame& baseTarget, pl_frame& renderImage, pl_frame& target, const int width, const int height, bool cadenceRepeat, uint64_t frameGeneration, uint64_t sourceSequence, double captureRateHz, const double nominalSourceRateHz, const VideoState& state, const VideoFrame& videoFrame, const std::shared_ptr<const QueuedFrame::ConvertedPayload>& convertedPayload, HdrPeakAnalysisCrop::TrustedPicture& hdrTrustedPicture, SubtitleCutPasteGeometry& relocatedSubtitle, SubtitleBoxPadding& safeSubtitlePadding, bool subtitleCompositionSucceeded, const pl_hook* submittedNls, const bool lowLatencyQueue, CustomHookChain::TemplateValues& hookTemplates, SigmaDeltaVectors::NextVectorGuard& nextVectorGuard, pl_render_params& frameParams, pl_render_errors& renderErrors, bool& extendedRangeRelabelled, TemporalHistoryPolicy::Decision& temporalEntrance);   // VPV-HOOK P4 f: defined in VP-V/segments/CoreSegments.inl
	void UpdatePipelineSlots(const RendererSettings& settings);   // VPV-HOOK P4-2: defined in VP-V/segments/CoreSegments.inl

// ---- M2 P5b-3, P5a-5, P11a-d/e/f (bodies: DejudderPolicyRunner.inl, VectorEngineEstimate.inl, EngineKeeper.inl,
// IntentMotionMethods.inl, LedIntentMethods.inl, LedSdrLiftMethods.inl, CalibrationPresentMethods.inl)
	using DejudderEstimateCall = VpMotion::DejudderEstimateCallT<QueuedFrame::ConvertedPayload, VideoFrameFormatterOutputContract>;   // VPV-HOOK M2 P5b-3
	void RunDejudderPolicy(const DejudderEstimateCall& call);   // VPV-HOOK M2 P5b-3: defined in VP-V/modules/motion/consumers/DejudderPolicyRunner.inl
	void ConfigureIntentInterpreter();   // VPV-HOOK P11a-f: defined in VP-V/modules/drive/led_compensation/LedIntentMethods.inl
	void ConfigureIntentMotion();   // VPV-HOOK P11a-f: defined in VP-V/modules/motion/consumers/IntentMotionMethods.inl
	void ConfigureIntentAmbient();   // VPV-HOOK P11a-f: defined in VP-V/modules/drive/led_compensation/LedIntentMethods.inl
	double IntentTargetBlackNits(uint64_t sourceSequence);   // VPV-HOOK P11a-f: defined in LedIntentMethods.inl
	double EaseBlackShare(double measured, bool haveMeasurement);   // VPV-HOOK P11a-f: defined in IntentMotionMethods.inl
	void EvaluateIntentBlackDisplay(const SceneDescriptor& scene, const DisplayProfile& display);   // VPV-HOOK P11a-f: defined in LedIntentMethods.inl
	double IntentFrameBlackNits(uint64_t sourceSequence, bool inputIsSdr, const pl_frame& image);   // VPV-HOOK P11a-d: defined in VP-V/modules/drive/led_compensation/LedSdrLiftMethods.inl
	void UpdateAmbientSdrLift(double renderBlackNits, bool inputIsSdr, const pl_frame& image);   // VPV-HOOK P11a-d: defined in LedSdrLiftMethods.inl
	static double LedDisplayGamma(enum pl_color_transfer transfer);   // VPV-HOOK P11a-d: defined in LedSdrLiftMethods.inl
	bool PresentCalibrationPattern();   // VPV-HOOK P11a-e: defined in VP-V/modules/output/calibration_lut/CalibrationPresentMethods.inl
	void WarmIdleMotionEngine(const VideoFrameFormatterOutputContract& contract, bool lossless422, bool nativeRgb);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/EngineKeeper.inl
	void PollMotionEngineBudget(int width, int height, bool engineHeld);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/EngineKeeper.inl
	bool QueryMotionEngineBudget(uint64_t& usage, uint64_t& budget);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/EngineKeeper.inl
	// Interpolation: the decision when it changes (at most one line per 5 s), with the
	// measured rates it came from.
	void LogInterpolationDecision(const InterpolationPolicy::Input& in);   // VPV-HOOK M2 P5b-3: defined in VP-V/modules/motion/consumers/DejudderPolicyRunner.inl
	// Estimate ahead: at most one line per 5 s, with the paths so far and the
	// last reason a frame was not estimated ahead.
	void LogDejudderAhead();   // VPV-HOOK M2 P5b-3: defined in VP-V/modules/motion/consumers/DejudderPolicyRunner.inl
	bool UploadDejudderPlanes(const std::shared_ptr<const QueuedFrame::ConvertedPayload>& payloadPtr, pl_tex (&dst)[2], DejudderPlaneUpload* upload = nullptr, uint64_t sequence = 0);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/VectorEngineEstimate.inl
	bool TakeNextPlanes(const std::shared_ptr<const QueuedFrame::ConvertedPayload>& payload, uint64_t sourceSequence, int width, int height, int chromaHeight, size_t rowBytes, bool flipped, pl_plane* out);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/VectorEngineEstimate.inl
	bool RunDejudderEstimate(const Dejudder::Planes& a, const Dejudder::Planes& b, uint64_t aSequence, uint64_t bSequence, bool ahead = false);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/VectorEngineEstimate.inl
	bool EstimateAhead(uint64_t sourceSequence, uint64_t nextSourceSequence, bool renderedPath, AlphaFrameGpuTimingScope* timing = nullptr, bool forEntranceOnce = false);   // VPV-HOOK P5a-5: defined in VP-V/modules/motion/estimation/VectorEngineEstimate.inl
	void DejudderHold(const char* why);   // VPV-HOOK M2 P5b-3: defined in VP-V/modules/motion/consumers/DejudderPolicyRunner.inl
	// The last hold lines at teardown, so the last holds are never lost.
	void FlushDejudderHolds();   // VPV-HOOK M2 P5b-3: defined in VP-V/modules/motion/consumers/DejudderPolicyRunner.inl
