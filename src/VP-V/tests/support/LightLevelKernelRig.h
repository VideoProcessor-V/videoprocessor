// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// The P12 light-level kernel rig (tests only), moved unchanged out of RegionCropOwnerE3bTests.cpp (P-REPAIR E3b red) so CF-D red A
// reuses it instead of a copy: a real VpLaneProducts::LightLevelKernel prepared on a CropVariantE3bRig World's device behind a hub
// stand-in for the skeleton (Skeleton::IExternalDemand::LightLevelKernelOf), which the P12 crop owner (regions/P12CropFill.h) needs.
// CF-D addition: PreparedKernel / LightRig take the prepared dims (default kW x kH, the E3b rig's frame, as before the move).
// Include after CropVariantE3bRig.h (same anonymous namespace convention: one copy per test file).
#pragma once

#include <VP-V/tests/support/CropVariantE3bRig.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/control/skeleton/SkeletonFacts.h>
#include <VP-V/modules/input/source_analysis/lane/LaneGpuLightKernel.h>
#include <VP-V/modules/input/source_analysis/regions/P12CropFill.h>

#include <map>
#include <memory>
#include <string>
#include <utility>

namespace VideoProcessorTest
{
	namespace
	{
		// The light-level kernel's texture store (the dispatcher's role: the kernel creates no textures; as SkeletonGpuDispatcher's
		// StaticStore: sampleable rgba32f, (owner, slot) keyed).
		struct TestStaticTextures : VpLaneProducts::IStaticTextures
		{
			pl_gpu gpu = nullptr;
			std::map<std::pair<const void*, int>, pl_tex> tex;
			std::string error;
			pl_tex Rgba32f(const void* owner, int slot, int w, int h, const float* rgba, bool replace) override
			{
				const auto key = std::make_pair(owner, slot);
				const auto it = tex.find(key);
				if (it != tex.end())
				{
					if (!replace)
						return it->second;
					pl_tex_destroy(gpu, &it->second);
					tex.erase(it);
				}
				pl_tex_params p{};
				p.w = w;
				p.h = h;
				p.format = pl_find_named_fmt(gpu, "rgba32f");
				p.sampleable = true;
				p.initial_data = rgba;
				const pl_tex t = p.format != nullptr ? pl_tex_create(gpu, &p) : nullptr;
				if (t == nullptr)
				{
					error = "test store: rgba32f texture refused";
					return nullptr;
				}
				tex[key] = t;
				return t;
			}
			void Forget(const void* owner) override
			{
				for (auto it = tex.begin(); it != tex.end();)
				{
					if (it->first.first != owner)
					{
						++it;
						continue;
					}
					pl_tex_destroy(gpu, &it->second);
					it = tex.erase(it);
				}
			}
			std::string LastError() const override { return error; }
			~TestStaticTextures() { Clear(); }
			void Clear()
			{
				if (gpu)
					for (auto& t : tex)
						pl_tex_destroy(gpu, &t.second);
				tex.clear();
			}
		};

		// The skeleton's external demand as the P12 crop owner sees it: only the host's lane P12 kernel (`kernel` for every host;
		// `kernel` is switched when a host moves to another device: the lane kernel is the device's).
		struct LightDemand : Vpv::Skeleton::IExternalDemand
		{
			VpLaneProducts::LightLevelKernel* kernel = nullptr;
			void SetExternalDemand(const void*, const void*, const std::vector<VpSkeleton::ConsumerDecl>&,
				const std::vector<VpSkeleton::ProductId>&) override {}
			void ClearExternalDemand(const void*, const void*) override {}
			VpLaneProducts::LightLevelKernel* LightLevelKernelOf(const void*) override { return kernel; }
		};

		// A real LightLevelKernel prepared on one World's device (and its texture store); released with the device alive.
		struct PreparedKernel
		{
			pl_gpu gpu = nullptr;
			TestStaticTextures store;
			VpLaneProducts::LightLevelKernel kernel;
			struct ScopedKernelRelease
			{
				pl_gpu& gpu;
				VpLaneProducts::LightLevelKernel& kernel;
				~ScopedKernelRelease()
				{
					if (gpu)
						kernel.Release(gpu);
				}
			} kernelGuard{ gpu, kernel };
			explicit PreparedKernel(World& w, int dimsW = kW, int dimsH = kH)
			{
				gpu = w.gpu;
				store.gpu = w.gpu;
				kernel.SetStaticTextures(&store);
				VpSkeleton::Dims d;
				d.width = dimsW;
				d.height = dimsH;
				const bool prepared = kernel.Prepare(w.gpu, w.dispatch, d);
				Assert::IsTrue(prepared, ExtendedRangeGpuProbe::ToWide("P12 kernel: " + kernel.LastError() + " / " + store.error).c_str());
			}
			~PreparedKernel() = default;
			PreparedKernel(const PreparedKernel&) = delete;
			PreparedKernel& operator=(const PreparedKernel&) = delete;
		};

		struct LightSkeleton : Vpv::Hub::ISkeletonModule
		{
			LightDemand demand;
			const char* Name() const override { return "test.p_repair_e3b.light_skeleton"; }
			void* Query(const char* id) override
			{
				return id != nullptr && std::string(id) == Vpv::Skeleton::kExternalDemandQueryId
					? static_cast<Vpv::Skeleton::IExternalDemand*>(&demand) : nullptr;
			}
		};

		// A real LightLevelKernel prepared on the World's device, handed out by a hub stand-in for the skeleton; with `p12Module`
		// the production P12CropModule is in the hub too (its OnLifecycle receives the hub's lifecycle fan-out). Declare it AFTER
		// the World (it goes first: the hub is reset, the kernel and its store released while the device lives).
		struct LightRig
		{
			PreparedKernel prepared;
			LightDemand* demand = nullptr;   // owned by the hub's stand-in module
			explicit LightRig(World& w, bool p12Module = false, int dimsW = kW, int dimsH = kH) : prepared(w, dimsW, dimsH)
			{
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
				std::unique_ptr<LightSkeleton> skeleton(new LightSkeleton());
				skeleton->demand.kernel = &prepared.kernel;
				demand = &skeleton->demand;
				Vpv::Hub::ExtensionHub::Instance().AddModule(std::move(skeleton));
				if (p12Module)
					Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new R::P12CropModule()));
			}
			~LightRig()
			{
				demand = nullptr;
				Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			LightRig(const LightRig&) = delete;
			LightRig& operator=(const LightRig&) = delete;
		};
	}
}
