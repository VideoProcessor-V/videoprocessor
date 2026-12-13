// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Global camera model: the GPU form of the direct photometric refinement (doc 103 s5 R3-GPU, stage 1). The same
// algorithm as PhotometricRefine.cpp (the CPU reference, which stays the definition), run as D3D11 compute on the
// producer worker's own device (MotionAheadProducer.cpp CreateDevice): candidate pass + gradient histogram, the
// deterministic strongest-gradient selection (threshold bin, raster-order ties, row prefix), then per Gauss-Newton
// pass the residuals, an exact radix-select median of |r|, the Huber-weighted normal equations as a fixed-order
// reduction, and a one-thread solve / inverse-compositional update; the verification sums last. Every pass is
// dispatched up front (passes after convergence are no-ops), so a call is one submission and ONE readback, which
// can be collected later (async). The arithmetic is double (SM 5.0 double ops only: add / mul / compare; division,
// reciprocal and square root by Newton steps from float), so the result matches the CPU reference to rounding and
// repeats byte-equal on the same device. The final status decisions (degenerate, correction, gain range,
// improvement) run on the CPU from the read-back values with the CPU code's own geometry functions.
//
// Input: one interface (RefineLumaInput). Stage 1 implements the CPU-upload path only (RefineUploadInput: the
// producer's HalfLuma8 / quarter 8-bit buffer, or full-resolution 10-bit codes from AnalysisLumaSource as R16);
// the twin / fence inputs (lane\shared EngineLumaGpu) are a later swap behind the same interface. Wired (CE-R3-GPU-FORM) on the
// one camera fit thread (link/CameraFitWorker.cpp): its own D3D11 device on the RENDER adapter (H2, camera audit 2026-11-28),
// Submit + a non-blocking Collect bounded by the pair period (SkippedLate when later), status lines "camera photometric refine"
// (outcomes, path, GPU failures) and "camera photometric refine GPU" (adapter, late pairs). See README.md "Photometric refinement (R3)".
#pragma once

#include <cstdint>
#include <string>

#include "PhotometricRefine.h"

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11ShaderResourceView;

namespace CameraModel
{
	// GPU-side failures. Each is also reported as the CPU-equivalent status SkippedNoLuma (the caller falls back exactly as
	// for a missing pair), but counted apart here so the fallback stays visible (no silent fallbacks): the GPU unavailable
	// or no context, luma beyond the GPU size limits, resource creation (Ensure), event query / readback.
	enum class RefineGpuFailure { None = 0, Unavailable, Limit, Ensure, Readback, Count };
	inline const char* RefineGpuFailureText(RefineGpuFailure f)
	{
		switch (f)
		{
		case RefineGpuFailure::Unavailable: return "gpu unavailable";
		case RefineGpuFailure::Limit: return "gpu size limit";
		case RefineGpuFailure::Ensure: return "gpu resource creation failed";
		case RefineGpuFailure::Readback: return "gpu readback failed";
		default: return "none";
		}
	}
	struct RefineGpuFailureCounters
	{
		uint64_t byKind[static_cast<int>(RefineGpuFailure::Count)] = {};
		uint64_t droppedPending = 0;   // Submit while a result was still in flight: that result was discarded uncollected
		uint64_t Of(RefineGpuFailure f) const { return byKind[static_cast<int>(f)]; }
	};

	// The pair as two R8_UINT or R16_UINT textures on the refiner's device (codes; same conventions as LumaPairView).
	struct RefineGpuLuma
	{
		ID3D11ShaderResourceView* from = nullptr;   // frame N-1 (template)
		ID3D11ShaderResourceView* to = nullptr;     // frame N
		int width = 0, height = 0;
		bool r16 = false;
		double sourcePxPerPixel = 0;
		double codeScale = 1;
	};

	// The input interface: produces the GPU pair for one call. Implementations own their textures.
	class RefineLumaInput
	{
	public:
		virtual ~RefineLumaInput() {}
		virtual bool Prepare(ID3D11DeviceContext* context, RefineGpuLuma* out, std::string* why) = 0;
		virtual const char* PathName() const = 0;
	};

	// Stage 1 input: uploads a CPU pair (LumaPairView: 8-bit engine luma, or R16 codes such as full-resolution 10-bit
	// luma with codeScale 255 / 1023) with UpdateSubresource. The view's planes must stay valid until Prepare returns.
	class RefineUploadInput : public RefineLumaInput
	{
	public:
		RefineUploadInput();
		~RefineUploadInput();
		bool Init(ID3D11Device* device, std::string* why);
		void Set(const LumaPairView& view) { m_view = view; m_fromId = 0; m_toId = 0; }
		// GEM-142 (MC-PHOTO / P0-5): verified frame-id overload; Prepare() swaps tex[0] <-> tex[1] and
		// uploads only the new `to` plane when `fromId != 0 && toId != 0 && fromId != toId && cachedTex1 == fromId`.
		void Set(const LumaPairView& view, uint64_t fromId, uint64_t toId) { m_view = view; m_fromId = fromId; m_toId = toId; }
		void InvalidateCache();
		int LastUploadedPlanesForTest() const { return m_lastUploadedPlanes; }
		bool Prepare(ID3D11DeviceContext* context, RefineGpuLuma* out, std::string* why) override;
		const char* PathName() const override { return "cpu upload"; }
		double LastUploadCpuMs() const { return m_uploadMs; }   // CPU time of the UpdateSubresource calls (the GPU copy is measured by the caller)
		uint64_t AllocatedVramBytes() const;

	private:
		RefineUploadInput(const RefineUploadInput&);
		RefineUploadInput& operator=(const RefineUploadInput&);
		struct Tex;
		Tex* m_tex;
		LumaPairView m_view;
		uint64_t m_fromId = 0, m_toId = 0;
		int m_lastUploadedPlanes = 0;
		double m_uploadMs = 0;
	};

	struct RefineGpuTiming
	{
		bool valid = false;
		double gpuMs = 0;                           // GPU time of the refinement dispatches (timestamp queries)
	};

	// One per producer worker (owns its shaders and scratch on that worker's device). NOT thread-safe; the device
	// context is the caller's (the producer worker's immediate context).
	// Test-only (C6-2 U24): the exact HLSL text handed to D3DCompile (RobustStats::kMadToSigmaHlsl + the kernels).
	std::string RefineHlslSourceForTest();

	class PhotometricRefinerGpu
	{
	public:
		explicit PhotometricRefinerGpu(const RefineOptions& options = RefineOptions());
		~PhotometricRefinerGpu();
		// Compiles the kernels and checks the device (SM 5.0 double ops). False = unavailable, with the reason.
		bool Init(ID3D11Device* device, std::string* why);
		bool Available() const { return m_ready; }
		const std::string& UnavailableReason() const { return m_why; }

		// Queues one refinement (one submission). A result still in flight from the previous Submit is DISCARDED uncollected
		// (one call at a time; counted as Failures().droppedPending). False when nothing was queued: the call's result is then final and
		// returned by Collect at once (Skipped* statuses, exactly as the CPU reference; or the GPU is unavailable,
		// reported as SkippedNoLuma with the reason in LastError()). picture / mask / model as PhotometricRefiner::Refine.
		bool Submit(ID3D11DeviceContext* context, const Params& model, const RefineGpuLuma& luma, const Rect& picture, const InlierMask& mask);
		// The result of the last Submit. wait = false returns false while the GPU has not finished (poll again later).
		bool Collect(ID3D11DeviceContext* context, bool wait, RefineResult* out);
		// R-H2: a submission is still in flight (its result not collected yet).
		bool Pending() const;
		// Submit + Collect(wait).
		RefineResult Refine(ID3D11DeviceContext* context, const Params& model, const RefineGpuLuma& luma, const Rect& picture, const InlierMask& mask);

		void EnableTiming(bool on) { m_timing = on; }
		const RefineGpuTiming& LastTiming() const { return m_lastTiming; }
		const std::string& LastError() const { return m_lastError; }
		const RefineCounters& Counters() const { return m_counters; }
		const RefineOptions& Options() const { return m_options; }
		void SetFadePrior(bool inFade, double g = 1.0, double off = 0.0) { m_options.knownInFade = inFade; m_options.initGain = g; m_options.initOffset = off; }
		void ResetCounters() { m_counters = RefineCounters(); m_failures = RefineGpuFailureCounters(); }
		// The last call's GPU-side failure (None when the status came from the algorithm) and the per-kind counts.
		RefineGpuFailure LastFailure() const { return m_lastFailure; }
		const RefineGpuFailureCounters& Failures() const { return m_failures; }
		// Test inspection hooks (GEM-219 / GEM-220 / M2-10): verify colTab/rowTab cache hits, tiled vs untiled CSCand parity,
		// and skipped unused S_FILT==0 dispatches.
		uint64_t TabUploadsForTest() const { return m_tabUploads; }
		void SetCandTiledForTest(bool tiled) { m_candTiled = tiled; }
		uint32_t LastSubmittedDispatchesForTest() const { return m_lastSubmittedDispatches; }
		bool LastFilterEngagedForTest() const { return m_lastFilterEngaged; }
		uint64_t AllocatedVramBytes() const;

	private:
		PhotometricRefinerGpu(const PhotometricRefinerGpu&);
		PhotometricRefinerGpu& operator=(const PhotometricRefinerGpu&);
		struct Impl;
		Impl* m_impl;
		RefineOptions m_options;
		RefineCounters m_counters;
		bool m_ready = false;
		bool m_timing = false;
		bool m_candTiled = true;
		bool m_lastFilterEngaged = false;
		uint32_t m_lastSubmittedDispatches = 0;
		uint64_t m_tabUploads = 0;
		std::string m_why, m_lastError;
		RefineGpuTiming m_lastTiming;
		RefineGpuFailure m_lastFailure = RefineGpuFailure::None;
		RefineGpuFailureCounters m_failures;
		void Fail(RefineGpuFailure f) { m_lastFailure = f; ++m_failures.byKind[static_cast<int>(f)]; }
	};
}
