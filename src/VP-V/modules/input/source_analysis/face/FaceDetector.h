// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// input.source_analysis/face: the YuNet runner (ONNX Runtime, loaded at run time like the subtitle detector's precedent:
// onnxruntime.dll + DirectML.dll from one directory, never linked). Three backends:
//   Cpu           the ORT CPU execution provider: THE reference (tests)
//   DirectMl      the DirectML EP on the RENDERER's adapter only (DetectorConfig::adapterLuid; unknown / not found = a visible absence): production
//   DirectMlWarp  the DirectML EP on a D3D12 device made on the WARP adapter (tests only: the CPU-vs-GPU parity on WARP)
// There is no automatic CPU fallback in production: a DirectML failure is an Absence (visible), never a silent CPU run.
// Everything after the network (decode, NMS, mapping, rasterisation) is FaceMask.h, shared by every backend.
//
// Threading: one Detector per thread at a time (the unit's own worker). Open() is the slow part (session creation) and runs on
// that worker, never on the delivery or render thread.

#include "FaceMask.h"

#include <memory>
#include <string>
#include <vector>

namespace FaceMask
{
	enum class Backend : uint8_t { Cpu, DirectMl, DirectMlWarp };

	inline const char* Token(Backend b)
	{
		switch (b) {
		case Backend::Cpu: return "cpu";
		case Backend::DirectMl: return "directml";
		case Backend::DirectMlWarp: return "directml-warp";
		}
		return "?";
	}

	constexpr const wchar_t* kModelFileName = L"face_detection_yunet_2026may.onnx";

	// The two Open() failure texts that mean "the renderer's adapter is not usable YET" (LUID unknown, or not among the DXGI
	// adapters). The producer retries only these at the next reconcile; the detector throws exactly these strings.
	constexpr const char* kAdapterUnknownText = "render adapter unknown (no adapter LUID): the face detector waits for it";
	constexpr const char* kAdapterNotFoundText = "render adapter not found among the DXGI adapters";

	struct DetectorConfig {
		std::wstring runtimeDir;   // holds onnxruntime.dll (+ DirectML.dll, onnxruntime_providers_shared.dll); empty = the exe's dir
		std::wstring modelPath;    // empty = <the exe's dir>\face_detection_yunet_2026may.onnx (beside the subtitle model)
		Backend backend = Backend::DirectMl;
		// The renderer's adapter LUID (HighPart << 32 | LowPart); 0 = unknown. Backend::DirectMl runs ONLY on this adapter: 0 or an
		// adapter that is not found makes Open fail with a visible reason (retried at the next reconcile), never another adapter.
		uint64_t adapterLuid = 0;
		int maxModelWidth = 640;   // network input width cap (multiple of 32); faces from ~10 model px are found
		DecodeParams decode;
	};

	// The raw heads of one run, copied out (the parity test compares these across backends).
	struct RawHeads {
		int modelW = 0, modelH = 0;
		std::vector<float> cls[3], obj[3], bbox[3];
		HeadOutputs View() const
		{
			HeadOutputs h;
			for (int i = 0; i < 3; ++i)
			{
				h.cls[i] = cls[i].data(); h.obj[i] = obj[i].data(); h.bbox[i] = bbox[i].data();
				h.count[i] = cls[i].size();
				if (obj[i].size() != h.count[i] || bbox[i].size() != 4 * h.count[i])
					h.count[i] = size_t(-1);   // fails DecodeYuNet's count check: never a silent mismatch
			}
			return h;
		}
	};

	class Detector
	{
	public:
		Detector();
		~Detector();
		Detector(const Detector&) = delete;
		Detector& operator=(const Detector&) = delete;

		// Loads the runtime and the model on the configured backend. False = state() says why (NoRuntime / NoModel / NoDevice).
		bool Open(const DetectorConfig& cfg);
		bool IsOpen() const;
		Absence State() const;             // None once open
		const std::string& LastError() const;
		std::string DeviceName() const;    // the adapter (DirectML) or "cpu"

		// One inference on a prepared input. False = InferenceFailed (LastError has the runtime's message).
		bool RunRaw(const ModelInput& in, RawHeads& out);
		// Thread-safe, callable from any thread: cuts the run in flight short (ORT RunOptionsSetTerminate; that run then fails) and
		// makes every later run fail at once. It cannot interrupt Open(). Used when the unit retires (FaceMask::Retire).
		void RequestTerminate();
		// RunRaw + DecodeYuNet + MapToSource: the kept faces in SOURCE pixels.
		bool Detect(const ModelInput& in, int srcW, int srcH, std::vector<Box>& faces, bool* truncated = nullptr);

		// The run-time directory default: the directory of VideoProcessor.exe (the subtitle detector's precedent).
		static std::wstring ExeDirectory();

	private:
		class Impl;
		std::unique_ptr<Impl> impl_;
	};
}
