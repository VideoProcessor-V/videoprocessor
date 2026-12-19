// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include "RendererAbiBridge.h"

#include <VP-V/modules/control/renderer/VpvRenderer.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvActivityToastInterface.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpuHooks.h>
#include <VP-V/abi/VpvAttachGate.h>
#include <VP-V/abi/VpvHdr10PlusInterface.h>
#include <VP-V/abi/VpvHdrVetoSceneInterface.h>
#include <VP-V/host/VpvLvrSeam.h>

#include <DebugLog.h>
#include <atomic>
#include <cstring>
#include <exception>

// VP-V extension ABI (M2 P2, D-P2b): the export the loader requires (VpvPluginGuard.h refuses a DLL without it or
// with another number). It lives here, in a VP-V file compiled into both renderer DLLs, so the host's export file
// stays Bill's; the name must equal Vpv::kVpvAbiExport (checked by PluginGuardTests against the built DLLs).
extern "C" __declspec(dllexport) uint32_t __cdecl
VideoProcessorLibplaceboVpvAbi()
{
	return Vpv::kVpvExtensionAbi;
}

namespace
{
	Vpv::AttachGate g_attachGate;   // this DLL instance's handshake state
	std::atomic<uint64_t> g_abiBoundaryFaults{ 0 };

	void RecordAbiFault(const char* op, const char* what) noexcept
	{
		const uint64_t n = g_abiBoundaryFaults.fetch_add(1, std::memory_order_relaxed) + 1;
		if (n <= 3u || (n & 255u) == 0u)
		{
			try
			{
				DebugLog::Log("VP-V ABI boundary fault in %s (#%llu): %s",
					op ? op : "unknown",
					static_cast<unsigned long long>(n),
					(what && what[0]) ? what : "unknown exception");
			}
			catch (...)
			{
			}
		}
	}
}

// F1 of the P2 opus gate: the attach export. A VP loader calls it with kVpvExtensionAbi after the pairing checks;
// until then VideoProcessorLibplaceboCreateRenderer returns nullptr (a host that never attaches, such as Bill's, gets
// its own visible "failed to create a renderer").
extern "C" __declspec(dllexport) bool __cdecl
VideoProcessorLibplaceboVpvAttach(uint32_t abi)
{
	try
	{
		const bool accepted = g_attachGate.Attach(abi);
		DebugLog::Log("VP-V extension attach: abi=%u expected=%u %s", abi, Vpv::kVpvExtensionAbi, accepted ? "accepted" : "refused");
		return accepted;
	}
	catch (const std::exception& e)
	{
		RecordAbiFault("VideoProcessorLibplaceboVpvAttach", e.what());
		return false;
	}
	catch (...)
	{
		RecordAbiFault("VideoProcessorLibplaceboVpvAttach", nullptr);
		return false;
	}
}

namespace Vpv
{
	bool IsAttached() noexcept
	{
		return g_attachGate.IsAttached();
	}

	bool AttachedForCreate()
	{
		if (g_attachGate.IsAttached())
			return true;
		// VPV-FALLBACK unattached-original-lock: Owner ruling #791 locks unattached direct-DLL callers to Bill's Original pathway with QueryExtension blocked
		DebugLog::Log("VP Renderer created without VP-V extension attach (expected ABI %u): "
			"locked to Bill's Original pathway (VP-V extensions disabled)", kVpvExtensionAbi);
		return false;
	}

	namespace
	{
		class LibplaceboAbiBridge final : public RendererAbiBridge
		{
		public:
			explicit LibplaceboAbiBridge(Renderer& renderer)
				: activityToast_(renderer)
				, activityToastHostId_(renderer)
				, hdrVetoScene_(renderer)
				, hdr10PlusSideData_(renderer)
				, inner_(renderer)
			{
			}

			void* Query(const char* iid) override
			{
				if (iid && std::strcmp(iid, IVpvActivityToast::Iid()) == 0)
					return static_cast<IVpvActivityToast*>(&activityToast_);
				if (iid && std::strcmp(iid, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid) == 0)
					return static_cast<Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId*>(&activityToastHostId_);
				if (iid && std::strcmp(iid, IVpvHdrVetoScene::Iid()) == 0)
					return static_cast<IVpvHdrVetoScene*>(&hdrVetoScene_);
				if (iid && std::strcmp(iid, IVpvHdr10PlusSideData::Iid()) == 0)
					return static_cast<IVpvHdr10PlusSideData*>(&hdr10PlusSideData_);
				return inner_.Query(iid);
			}

		private:
			struct ActivityToastImpl final : IVpvActivityToast
			{
				explicit ActivityToastImpl(LibplaceboVideoRenderer& r) : renderer(r) {}
				bool SetOverlay(const uint32_t* bgraPixels, int width, int height, int strideBytes, int corner) override
				{
					try { return VpvHostAccess::SetActivityToastOverlay(renderer, bgraPixels, width, height, strideBytes, corner); }
					catch (const std::exception& e) { RecordAbiFault("ActivityToast::SetOverlay", e.what()); return false; }
					catch (...) { RecordAbiFault("ActivityToast::SetOverlay", nullptr); return false; }
				}
				bool GetSnapshot(VpvActivityToast::LiveActivitySnapshot& snapshot) const override
				{
					try { return VpvHostAccess::GetActivityToastSnapshot(renderer, snapshot); }
					catch (const std::exception& e) { RecordAbiFault("ActivityToast::GetSnapshot", e.what()); return false; }
					catch (...) { RecordAbiFault("ActivityToast::GetSnapshot", nullptr); return false; }
				}
				LibplaceboVideoRenderer& renderer;
			};

			struct ActivityToastHostIdImpl final : Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId
			{
				explicit ActivityToastHostIdImpl(LibplaceboVideoRenderer& r) : renderer(r) {}
				uint64_t GetHostInstanceId() const override
				{
					try { return VpvHostAccess::GetActivityToastHostInstanceId(renderer); }
					catch (const std::exception& e) { RecordAbiFault("ActivityToastHostId::GetHostInstanceId", e.what()); return 0; }
					catch (...) { RecordAbiFault("ActivityToastHostId::GetHostInstanceId", nullptr); return 0; }
				}
				LibplaceboVideoRenderer& renderer;
			};

			struct HdrVetoSceneImpl final : IVpvHdrVetoScene
			{
				explicit HdrVetoSceneImpl(LibplaceboVideoRenderer& r) : renderer(r) {}
				void SyncSceneDemand(bool running) override
				{
					try { VpvHostAccess::SyncHdrVetoSceneDemand(renderer, running); }
					catch (const std::exception& e) { RecordAbiFault("HdrVetoScene::SyncSceneDemand", e.what());  }
					catch (...) { RecordAbiFault("HdrVetoScene::SyncSceneDemand", nullptr);  }
				}
				bool ResolveCaptureSequence(uint64_t captureCounter, int64_t timestampTicks, uint64_t& sourceSeqOut) const override
				{
					try { return VpvHostAccess::ResolveHdrVetoCaptureSequence(renderer, captureCounter, timestampTicks, sourceSeqOut); }
					catch (const std::exception& e) { RecordAbiFault("HdrVetoScene::ResolveCaptureSequence", e.what()); return false; }
					catch (...) { RecordAbiFault("HdrVetoScene::ResolveCaptureSequence", nullptr); return false; }
				}
				bool PeekSceneCut(uint64_t sequence, bool& cutOut) const override
				{
					try { return VpvHostAccess::PeekHdrVetoSceneCut(renderer, sequence, cutOut); }
					catch (const std::exception& e) { RecordAbiFault("HdrVetoScene::PeekSceneCut", e.what()); return false; }
					catch (...) { RecordAbiFault("HdrVetoScene::PeekSceneCut", nullptr); return false; }
				}
				uint64_t LatestSealedSceneSequence(uint64_t* storeDepthOut) const override
				{
					try { return VpvHostAccess::LatestSealedHdrVetoSceneSequence(renderer, storeDepthOut); }
					catch (const std::exception& e) { RecordAbiFault("HdrVetoScene::LatestSealedSceneSequence", e.what()); return 0; }
					catch (...) { RecordAbiFault("HdrVetoScene::LatestSealedSceneSequence", nullptr); return 0; }
				}
				LibplaceboVideoRenderer& renderer;
			};

			struct Hdr10PlusSideDataImpl final : IVpvHdr10PlusSideData
			{
				explicit Hdr10PlusSideDataImpl(LibplaceboVideoRenderer& r) : renderer(r) {}
				void NoteNextFrameHdr10Plus(const Hdr10PlusMetadata& meta) override
				{
					try { VpvHostAccess::NoteNextFrameHdr10Plus(renderer, meta); }
					catch (const std::exception& e) { RecordAbiFault("Hdr10PlusSideData::NoteNextFrameHdr10Plus", e.what());  }
					catch (...) { RecordAbiFault("Hdr10PlusSideData::NoteNextFrameHdr10Plus", nullptr);  }
				}
				bool NoteNextFrameHdr10PlusT35(const uint8_t* data, size_t size) override
				{
					try { return VpvHostAccess::NoteNextFrameHdr10PlusT35(renderer, data, size); }
					catch (const std::exception& e) { RecordAbiFault("Hdr10PlusSideData::NoteNextFrameHdr10PlusT35", e.what()); return false; }
					catch (...) { RecordAbiFault("Hdr10PlusSideData::NoteNextFrameHdr10PlusT35", nullptr); return false; }
				}
				void ClearPendingHdr10Plus() override
				{
					try { VpvHostAccess::ClearPendingHdr10Plus(renderer); }
					catch (const std::exception& e) { RecordAbiFault("Hdr10PlusSideData::ClearPendingHdr10Plus", e.what());  }
					catch (...) { RecordAbiFault("Hdr10PlusSideData::ClearPendingHdr10Plus", nullptr);  }
				}
				LibplaceboVideoRenderer& renderer;
			};

			ActivityToastImpl activityToast_;
			ActivityToastHostIdImpl activityToastHostId_;
			HdrVetoSceneImpl hdrVetoScene_;
			Hdr10PlusSideDataImpl hdr10PlusSideData_;
			RendererAbiBridgeT<Renderer> inner_;
		};
	}

	std::unique_ptr<RendererAbiBridge> MakeRendererAbiBridge(Renderer& renderer)
	{
		return std::unique_ptr<RendererAbiBridge>(new LibplaceboAbiBridge(renderer));
	}
}
