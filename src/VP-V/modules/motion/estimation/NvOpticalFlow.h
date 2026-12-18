// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// NVIDIA optical flow engine (NVOFA) as a motion source (owner 2026-10-14:
// an alternative, parallel path to VP's own matcher, feeding the same trust
// checks; auto only where it proves itself). This wraps the engine's D3D11
// interface: it loads nvofapi64.dll from the driver at run time (nothing is
// shipped), runs a frame pair in both directions with a confidence (cost)
// per vector, and reports why it is unavailable otherwise. The interface
// headers are NVIDIA's MIT-licensed ones (3rdparty/nvidia-optical-flow).

#include <d3d11.h>
#include <atlbase.h>

#include <atomic>
#include <cstdint>
#include <map>
#include <string>
#include <utility>

namespace NvOpticalFlow
{
	enum class Preset { Slow, Medium, Fast };

	// MOA-7: a texture's generation. The registration caches are keyed by (pointer, generation), because the allocator may hand a new
	// texture the address of a released one while the engine stays open (the cached registration would then name a dead resource).
	// The generation is a process-unique id kept in the texture's own D3D11 private data: a recreated texture has none yet and gets a
	// fresh one; the same texture always reads back the same one. BumpTextureGeneration gives the texture a new id (a test seam that
	// stands for "this address now holds another texture").
	// {7B1F7D0E-3C52-4F4B-9A31-5E0B6C1D2A47}
	inline const GUID& TextureGenerationGuid()
	{
		static const GUID guid = { 0x7b1f7d0e, 0x3c52, 0x4f4b, { 0x9a, 0x31, 0x5e, 0x0b, 0x6c, 0x1d, 0x2a, 0x47 } };
		return guid;
	}
	inline uint64_t BumpTextureGeneration(ID3D11Texture2D* texture)
	{
		static std::atomic<uint64_t> next{ 1 };
		const uint64_t id = next.fetch_add(1, std::memory_order_relaxed);
		if (texture)
			texture->SetPrivateData(TextureGenerationGuid(), sizeof(id), &id);
		return id;
	}
	// 0 for a null texture or when the private data cannot be read or written (the key then degrades to the pointer alone).
	inline uint64_t TextureGeneration(ID3D11Texture2D* texture)
	{
		if (!texture)
			return 0;
		uint64_t id = 0;
		UINT size = sizeof(id);
		if (SUCCEEDED(texture->GetPrivateData(TextureGenerationGuid(), &size, &id)) && size == sizeof(id) && id != 0)
			return id;
		return BumpTextureGeneration(texture);
	}
	using TextureKey = std::pair<ID3D11Texture2D*, uint64_t>;

	// SK-MV (doc 83, section 5): the runtime ONE-ENGINE GUARD. The vector engine owns exactly one NVOF session (Engine) per GPU: the
	// look-ahead producer's. Every Engine counts itself here while its driver session is open, keyed by the GPU
	// (the adapter's LUID, so a second device on the same GPU is the same GPU). Opening a second Engine on a GPU that already has
	// one is counted as a violation (the vector engine logs a rise, VectorEngine::PlanProducer); nothing is refused, so the guard changes no behaviour, and a test
	// asserts it stays at zero across the producer, the de-judder and the long-pair service. CFA-4 (owner 2026-12-05, OD:1176): the long
	// pair runs on the producer's ONE Engine session (its third job class, external hints enabled on that session only while a long pair
	// has been asked for); there is no separate hinted session any more, so SessionKind::Hinted stays in the enum (append-only) and is
	// counted 0.
	// Owner decision P-NVOF-SPLIT 2026-12-05 (supersedes the OD-15 interim "one shared stream"): the camera fit's pairs run in their
	// OWN unhinted session (Camera), opened only while the camera fit consumes the pair stream. It is counted apart from the Engine (never an
	// Engine violation) and is the producer's one allowed second Engine-class session per GPU: a second Camera session on one GPU is a
	// violation, counted by the same Violations(). The driver itself allows more than one session per GPU (the SDK headers set no
	// limit); the OF engine time-slices them.
	enum class SessionKind { Engine, Hinted /* retired by CFA-4: never opened, counted 0 */, Camera };
	struct Sessions
	{
		// The adapter LUID as one word. A device whose adapter cannot be queried gets kUnknownAdapterKey (its own key, never 0: 0 means
		// "all GPUs" in Open / Peak, so an unknown GPU is counted as a GPU of its own and cannot hide a second session).
		static constexpr uint64_t kUnknownAdapterKey = ~uint64_t(0);
		static uint64_t AdapterKey(ID3D11Device* device);
		static void Opened(SessionKind kind, uint64_t adapter);
		static void Closed(SessionKind kind, uint64_t adapter);
		static int Open(SessionKind kind, uint64_t adapter);    // sessions of `kind` open on that GPU now (adapter 0: all GPUs)
		static int MostOpenOnOneGpu(SessionKind kind);          // the highest open count on any single GPU (the guard's "exceeds 1")
		static int Peak(SessionKind kind, uint64_t adapter);    // the most open at once since the process started (adapter 0: the highest of any GPU)
		static unsigned long long Violations();                  // second Engine (or second Camera) sessions opened on a GPU that had one
		static void ResetForTest();                              // zeroes the table (tests only, nothing may be open)
	};

	struct Result
	{
		double gpuMs = 0.0;   // wall time from an idle GPU to the engine's completion (both directions)
	};

	class Engine
	{
	public:
		Engine() = default;
		Engine(const Engine&) = delete;
		Engine& operator=(const Engine&) = delete;
		~Engine();

		// The engine for frames of width x height on this device; false (and
		// LastError) when the driver, the GPU or the size is not supported. `kind` is how the open session is counted (Sessions):
		// the producer's shared stream is Engine, the camera fit's own stream is Camera.
		// CFA-4: `externalHints` opens the session with NV_OF_INIT_PARAMS::enableExternalHints (hint grid 4 = the output grid) when the driver
		// reports NV_OF_CAPS_SUPPORT_HINT_WITH_OF_MODE; false + LastError when it does not or the init refuses it (the caller may then open
		// without). The SDK takes the hint buffer per execute as optional (nvOpticalFlowCommon.h, NV_OF_EXECUTE_INPUT_PARAMS::externalHints),
		// so an execute without `hint` is the same call as on a session opened without hints.
		bool Open(ID3D11Device* device, ID3D11DeviceContext* context, int width, int height, Preset preset,
			bool costs = true, SessionKind kind = SessionKind::Engine, bool externalHints = false);
		void Close();
		void Unregister(ID3D11Texture2D* texture);
		bool IsOpen() const { return handle != nullptr; }
		int SessionWidth() const { return width; }
		int SessionHeight() const { return height; }
		bool ExternalHints() const { return handle != nullptr && hintsEnabled; }
		bool NeedsHintsModeSwitch(bool wantHints) const { return handle != nullptr && hintsEnabled && activeHintsMode != wantHints; }
		bool SwitchHintsMode(bool wantHints) { return NeedsHintsModeSwitch(wantHints) ? ReinitHintsMode(wantHints) : (handle != nullptr); }

		// Flow from `from` to `to` (forward) and back, one vector per 4x4
		// pixels (S10.5 fixed point, R16G16_SINT textures of width/4 x
		// height/4), and both costs (R8_UINT, higher = less sure; required when
		// opened with costs).
		// Inputs are R8_UNORM textures of the opened size. `hint` (CFA-4, long pair only): an R16G16_SINT texture of ceil(w/4) x ceil(h/4)
		// S10.5 vectors, forward from -> to; only on a session opened with external hints (else the run fails with its reason). A caller
		// that passes `hint` also passes continuous = false (the long pair is independent of the previous execute).
		bool Run(ID3D11Texture2D* from, ID3D11Texture2D* to, ID3D11Texture2D* forward, ID3D11Texture2D* backward,
			ID3D11Texture2D* forwardCost, ID3D11Texture2D* backwardCost, Result* result = nullptr, bool continuous = true,
			ID3D11Texture2D* hint = nullptr);

		// The texture formats the engine takes (for creating the textures).
		static DXGI_FORMAT InputFormat() { return DXGI_FORMAT_R8_UNORM; }
		static DXGI_FORMAT FlowFormat() { return DXGI_FORMAT_R16G16_SINT; }
		static DXGI_FORMAT CostFormat() { return DXGI_FORMAT_R8_UINT; }
		static constexpr int Grid = 4;

		const std::string& LastError() const { return error; }
		// MOA-7: how many textures this engine has registered with the driver (a reused texture adds none; a recreated one adds one).
		uint64_t Registrations() const { return registrations; }

	private:
		void DrainGpu();
		bool ReinitHintsMode(bool wantHints);
		void* Registered(ID3D11Texture2D* texture);

		void* module = nullptr;      // nvofapi64.dll
		void* functions = nullptr;   // NV_OF_D3D11_API_FUNCTION_LIST
		void* handle = nullptr;      // NvOFHandle
		CComPtr<ID3D11Device> device;
		CComPtr<ID3D11DeviceContext> context;
		CComPtr<ID3D11Query> queryStart;   // an event query (timing / close drain)
		struct RegisteredResource
		{
			void* buffer = nullptr;
			CComPtr<ID3D11Texture2D> texture;
		};
		std::map<TextureKey, RegisteredResource> registered;   // MOA-7: (pointer, texture generation) -> registered buffer + COM ref
		uint64_t registrations = 0;               // MOA-7: driver registrations made over this engine's life
		uint64_t sessionAdapter = 0;   // the GPU this session is counted under while its handle is open (Sessions)
		SessionKind sessionKind = SessionKind::Engine;   // the kind it is counted as (Open's argument)
		Preset sessionPreset = Preset::Medium;
		int width = 0, height = 0;
		bool costs = false;
		bool hintsEnabled = false;     // the open session supports external hints (opened with externalHints = true)
		bool activeHintsMode = false;  // the driver handle's current nvOFInit enableExternalHints mode
		std::string error;
	};

	// Copies `rows` rows of `rowBytes` bytes from a D3D11_USAGE_STAGING / CPU_ACCESS_READ texture into dst (tightly packed).
	// A failed Map returns false with hr set, leaves dst untouched and never leaves the texture mapped: the caller reports it visibly
	// (a failed readback must never fall through to stale or half-filled data). Moved here from the retired NvOpticalFlowHinted (CFA-4).
	bool ReadStagingRows(ID3D11DeviceContext* context, ID3D11Texture2D* staging, int rows, size_t rowBytes, uint8_t* dst, HRESULT& hr);

	// MV7: bytes of the ring textures one engine's user holds (the sizes follow the formats above, one flow and one cost texel per
	// Grid x Grid pixels): two sets of input (R8, w x h), flow (R16G16_SINT, 4 B) and cost (R8_UINT, 1 B); `hint` one more flow-sized
	// texture (the long pair's external hint). `readback` adds the two CPU-readback staging copies of flow and cost (D3D11 STAGING
	// textures): those live in SYSTEM RAM, not video memory, so the VRAM ledger passes false (the producer and the long pair do). The
	// driver's own session memory is not visible to the application and is NOT counted (the governor line says "textures").
	inline uint64_t RingBytes(int w, int h, bool readback, bool hint)
	{
		if (w < 1 || h < 1)
			return 0;
		const uint64_t gw = static_cast<uint64_t>((w + Engine::Grid - 1) / Engine::Grid);
		const uint64_t gh = static_cast<uint64_t>((h + Engine::Grid - 1) / Engine::Grid);
		const uint64_t grid = gw * gh;
		uint64_t perSet = static_cast<uint64_t>(w) * static_cast<uint64_t>(h) + grid * 4 + grid * 1;
		if (readback)
			perSet += grid * 4 + grid * 1;
		return 2 * perSet + (hint ? grid * 4 : 0);
	}
}
