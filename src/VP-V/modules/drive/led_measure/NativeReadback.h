// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

#include <d3d11.h>
#include <dxgi.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/gpu.h>

#include <cstddef>
#include <cstring>
#include <vector>

// A non-blocking GPU-to-CPU readback for D3D11 (bug hunt 34 item 1, 2026-10-31), shared by the
// adaptive scaling statistics, the source-resolution tiles and the camera link. The LED
// measurement's own copy (LedMeasurementHook) does NOT use this class: it still ends a
// D3D11_QUERY_EVENT per copy and polls it. The ablation record below implicates that pattern, so
// it is an OPEN determinism item (deliberately not changed in this branch).
//
// Why: on D3D11 libplacebo's pl_buf_poll always reports "ready" and pl_buf_read is a
// CopyResource followed by a blocking Map, so a "polled" readback makes the render thread wait
// for the GPU frame (ReadbackRing.h). Here each slot is a VP-owned D3D11 texture wrapped for
// libplacebo (a shader writes it with imageStore) and copied natively into a staging texture
// after the pass. Poll maps the staging copy with DO_NOT_WAIT: DXGI_ERROR_WAS_STILL_DRAWING means
// the GPU still holds the copy (Pending); success keeps the mapping for Read (Ready); any other
// result is an error (Failed), never "still pending": the slot is reported as failed so the
// caller can release it and show the failure through its own visible status.
//
// No event query (fx/dv-determinism, 2026-11-07): readiness is the Map itself, which D3D11
// documents as non-blocking with DO_NOT_WAIT. With an End(D3D11_QUERY_EVENT) here (and its GetData)
// the renders that followed varied from run to run in a whole-picture sub-code scalar; removing it
// made that variation rare. Whether the query itself or a GPU ordering hazard that its timing
// exposed is the cause is not established by that comparison; the branch's ablation record
// (arms with a dummy query, with a Flush, and the D3D11 debug layer) holds the evidence.
//
// Header-only (no project changes). Render thread only, like libplacebo's immediate context.
// Not D3D11 (or a format that cannot be stored): Create returns false and the caller keeps
// libplacebo's readback, where pl_buf_poll does report "busy".
namespace LedDrive
{
	// The outcome of polling one slot (a DO_NOT_WAIT Map: it does not wait for the GPU).
	enum class ReadState
	{
		Pending,   // DXGI_ERROR_WAS_STILL_DRAWING: the GPU still holds the copy; poll again later
		Ready,     // the copy is complete and mapped: Read returns it without waiting
		Failed     // any other HRESULT: an error (LastError); release the slot and surface it
	};

	class NativeTexReadback
	{
	public:
		NativeTexReadback() = default;
		NativeTexReadback(const NativeTexReadback&) = delete;
		NativeTexReadback& operator=(const NativeTexReadback&) = delete;
		~NativeTexReadback() { ReleaseNative(); }   // the pl_tex wrappers need Release(gpu) first

		// `slots` textures of w x h in `format` (DXGI_FORMAT_R32_FLOAT or R32G32B32A32_FLOAT:
		// typed UAV stores every D3D11 feature level 11 GPU supports).
		bool Create(pl_gpu gpu, int slots, int w, int h, DXGI_FORMAT format)
		{
			Release(owner);
			const pl_d3d11 d3d = gpu ? pl_d3d11_get(gpu) : nullptr;
			if (!d3d || !d3d->device || slots <= 0 || w <= 0 || h <= 0)
				return false;
			d3d->device->GetImmediateContext(&immediate);
			D3D11_TEXTURE2D_DESC desc{};
			desc.Width = static_cast<UINT>(w);
			desc.Height = static_cast<UINT>(h);
			desc.MipLevels = 1;
			desc.ArraySize = 1;
			desc.Format = format;
			desc.SampleDesc.Count = 1;
			desc.Usage = D3D11_USAGE_DEFAULT;
			desc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
			D3D11_TEXTURE2D_DESC staging = desc;
			staging.Usage = D3D11_USAGE_STAGING;
			staging.BindFlags = 0;
			staging.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
			bool ok = immediate != nullptr;
			slot.resize(static_cast<size_t>(slots));
			for (Slot& s : slot)
			{
				if (!ok) break;
				ok = SUCCEEDED(d3d->device->CreateTexture2D(&desc, nullptr, &s.tex)) &&
					SUCCEEDED(d3d->device->CreateTexture2D(&staging, nullptr, &s.staging));
				if (ok)
				{
					pl_d3d11_wrap_params wrap{};
					wrap.tex = s.tex;
					s.wrapped = pl_d3d11_wrap(gpu, &wrap);
					ok = s.wrapped && s.wrapped->params.storable;
				}
			}
			owner = gpu;
			if (!ok)
			{
				Release(gpu);
				return false;
			}
			return true;
		}

		bool Active() const { return !slot.empty() && immediate != nullptr; }
		int Slots() const { return static_cast<int>(slot.size()); }
		// The storage image a pass writes slot `i` into.
		pl_tex Target(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].wrapped : nullptr; }

		// After the pass that wrote Target(i) has been dispatched: libplacebo issues its D3D11
		// work on the immediate context as it goes, so the copy follows the pass on the GPU.
		// Starts a new round for the slot: a mapping or failure left from the last round is dropped.
		void Queue(int i)
		{
			if (!Valid(i) || !immediate) return;
			Slot& s = slot[static_cast<size_t>(i)];
			Unmap(s);
			s.failed = false;
			immediate->CopyResource(s.staging, s.tex);
		}

		// Does not wait for the GPU: a DO_NOT_WAIT map of the staging copy. Ready keeps the mapping open for the
		// Read that follows (one Map per copy, not a probe and a second Map); Failed latches the
		// HRESULT in LastError() until the slot is queued again.
		ReadState Poll(int i)
		{
			if (!Valid(i) || !immediate) return ReadState::Pending;
			Slot& s = slot[static_cast<size_t>(i)];
			if (s.failed) return ReadState::Failed;
			if (s.mapped) return ReadState::Ready;
			const HRESULT hr = immediate->Map(s.staging, 0, D3D11_MAP_READ, D3D11_MAP_FLAG_DO_NOT_WAIT, &s.map);
			const ReadState state = ClassifyMapResult(hr);
			if (state == ReadState::Ready)
				s.mapped = true;
			else if (state == ReadState::Failed)
			{
				s.failed = true;
				lastError = hr;
			}
			return state;
		}

		// The one rule for a DO_NOT_WAIT Map: success is Ready, DXGI_ERROR_WAS_STILL_DRAWING is the
		// only Pending, every other HRESULT (device removed, invalid call, out of memory...) is Failed.
		static ReadState ClassifyMapResult(HRESULT hr)
		{
			if (SUCCEEDED(hr)) return ReadState::Ready;
			return hr == DXGI_ERROR_WAS_STILL_DRAWING ? ReadState::Pending : ReadState::Failed;
		}

		bool Ready(int i) { return Poll(i) == ReadState::Ready; }

		// "Ever failed": the HRESULT of the most recent non-pending failure of any slot since Create
		// (S_OK when none). A later successful Poll or Queue does not clear it; the per-slot state
		// (Poll returning Failed) is what Queue resets.
		HRESULT LastError() const { return lastError; }
		bool Failed() const { return FAILED(lastError); }

		// Copies `rows` rows of `rowBytes` each into dst (tightly packed) from the copy Poll mapped
		// (or maps it now). False while the GPU still holds it (still pending), and on an error
		// (LastError / Poll report Failed). The slot is unmapped either way once it was read.
		bool Read(int i, void* dst, size_t rowBytes, int rows)
		{
			if (!Valid(i) || !immediate || !dst) return false;
			Slot& s = slot[static_cast<size_t>(i)];
			if (Poll(i) != ReadState::Ready) return false;
			const unsigned char* from = static_cast<const unsigned char*>(s.map.pData);
			unsigned char* to = static_cast<unsigned char*>(dst);
			for (int r = 0; r < rows; ++r)
				std::memcpy(to + static_cast<size_t>(r) * rowBytes, from + static_cast<size_t>(r) * s.map.RowPitch, rowBytes);
			Unmap(s);
			return true;
		}

		// Drops a Ready slot's mapping without reading it (the slot is queued again later).
		void Discard(int i)
		{
			if (Valid(i)) Unmap(slot[static_cast<size_t>(i)]);
		}

		// TESTS ONLY (induces a real Map failure): replaces slot i's staging texture with `staging`, taking over the
		// caller's reference; the previous staging texture is released and the slot's mapping dropped (a Failed latch stays until Queue).
		void ReplaceStagingForTest(int i, ID3D11Texture2D* staging)
		{
			if (!Valid(i)) { if (staging) staging->Release(); return; }
			Slot& s = slot[static_cast<size_t>(i)];
			Unmap(s);
			if (s.staging) s.staging->Release();
			s.staging = staging;
		}

		// Diagnostics and tests: the native textures behind slot i (not owned, no reference taken).
		ID3D11Texture2D* Texture(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].tex : nullptr; }
		ID3D11Texture2D* Staging(int i) const { return Valid(i) ? slot[static_cast<size_t>(i)].staging : nullptr; }

		// While the GPU that created it is alive (the wrappers are destroyed through that GPU,
		// whatever `gpu` says; `gpu` is only a check).
		void Release(pl_gpu gpu)
		{
			(void)gpu;
			for (Slot& s : slot)
				if (s.wrapped && owner)
					pl_tex_destroy(owner, &s.wrapped);
			ReleaseNative();
		}

	private:
		struct Slot
		{
			ID3D11Texture2D* tex = nullptr;
			ID3D11Texture2D* staging = nullptr;
			pl_tex wrapped = nullptr;
			D3D11_MAPPED_SUBRESOURCE map{};
			bool mapped = false;   // Poll mapped the staging copy; Read / Discard / Queue unmap it
			bool failed = false;   // Poll got an error HRESULT (until the next Queue)
		};

		bool Valid(int i) const { return i >= 0 && static_cast<size_t>(i) < slot.size(); }

		void Unmap(Slot& s)
		{
			if (s.mapped && immediate) immediate->Unmap(s.staging, 0);
			s.mapped = false;
		}

		void ReleaseNative()
		{
			for (Slot& s : slot)
			{
				Unmap(s);
				if (s.tex) s.tex->Release();
				if (s.staging) s.staging->Release();
			}
			slot.clear();
			if (immediate) { immediate->Release(); immediate = nullptr; }
			owner = nullptr;
			lastError = S_OK;
		}

		std::vector<Slot> slot;
		ID3D11DeviceContext* immediate = nullptr;
		pl_gpu owner = nullptr;
		HRESULT lastError = S_OK;
	};
}
