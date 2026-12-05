// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Soak-detector fixes (D:\codex\vp-handover\p3-audit\soak-detectors-spec.md): the tests that need the NEW interfaces of the
// spec. Kept in their own file so the other red tests of the package still build and run on c9a7edae8 without them (this
// file does not compile there: that is its expected red).
//
// Assumed signatures (the spec leaves them open; the integrator reconciles them with the blue diff):
//   B-P2  class GpuAttribution::OwnerScope { public: explicit OwnerScope(const char* owner); ~OwnerScope(); };
//         thread-local RAII (the SuppressPrivateCopyScope pattern: the previous owner is restored at the end of the scope);
//         GpuAttribution::NoteRenderPass(const pl_render_info*) uses the active scope owner as the pass's default owner.
//   C-P2  void ComputeOnce::Registry::Note(const std::string& unit, const std::string& variant, int64_t seq,
//                                         const ComputeOnce::Caller& caller, uint64_t era = 0);
//         a note of (unit, variant, seq) in an era other than the cell's starts a fresh cell; the same era is a duplicate.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/core/ComputeOnce.h>
#include <VP-V/core/GpuAttribution.h>
#include <VP-V/core/GpuAttributionPl.h>

#include <cstdint>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace SoakDetectorApiTestsNs
{
	struct AttributionOn
	{
		AttributionOn()
		{
			ComputeOnce::SetEnabled(true);
			GpuAttribution::Global().Reset();
		}
		~AttributionOn()
		{
			GpuAttribution::Global().Reset();
			ComputeOnce::SetEnabled(false);
		}
		AttributionOn(const AttributionOn&) = delete;
		AttributionOn& operator=(const AttributionOn&) = delete;
	};

	uint64_t OwnerPasses(const GpuAttribution::Registry& g, const std::string& owner)
	{
		for (const GpuAttribution::OwnerRow& o : g.Owners())
			if (o.owner == owner)
				return o.passes;
		return 0;
	}

	const ComputeOnce::UnitRow* FindRow(const ComputeOnce::Registry& r, const std::string& unit, const std::string& variant,
		std::vector<ComputeOnce::UnitRow>& keep)
	{
		keep = r.Rows();
		for (const ComputeOnce::UnitRow& row : keep)
			if (row.unit == unit && row.variant == variant)
				return &row;
		return nullptr;
	}

	TEST_CLASS(SoakDetectorApiTests)
	{
	public:
		// B-T3 (RED on c9a7edae8: OwnerScope does not exist). A 0-step "(unknown shader)" pass noted through the real
		// NoteRenderPass (the PassTimerHook path) inside a hook's OwnerScope is the hook's; nested scopes restore the outer owner;
		// the SAME pass on the SAME registry after the scope has ended is no hook's (control).
		TEST_METHOD(SoakDetB3OwnerScopeChargesAnUndescribedRenderPassToTheHook)
		{
			AttributionOn on;
			struct pl_shader_info_t shader{};
			shader.description = "(unknown shader)";
			shader.steps = nullptr;
			shader.num_steps = 0;
			struct pl_dispatch_info pass{};
			pass.shader = &shader;
			pass.last = 5000;
			struct pl_render_info info{};
			info.pass = &pass;
			info.stage = PL_RENDER_STAGE_FRAME;
			{
				GpuAttribution::OwnerScope outer("occlusion_mask");
				{
					GpuAttribution::OwnerScope inner("dejudder_cache");
					GpuAttribution::NoteRenderPass(&info);
				}
				GpuAttribution::NoteRenderPass(&info);
			}
			GpuAttribution::NoteRenderPass(&info);
			const GpuAttribution::Registry& g = GpuAttribution::Global();
			Assert::AreEqual<uint64_t>(3, g.Passes(), L"three passes noted");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "dejudder_cache"), L"the inner scope's owner");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "occlusion_mask"), L"the outer owner is restored after the inner scope");
			Assert::AreEqual<uint64_t>(1, OwnerPasses(g, "pathway:libplacebo_undescribed"), L"control: no owner after the scope");
			Assert::AreEqual<uint64_t>(0, OwnerPasses(g, "pathway:libplacebo_render"), L"never Bill's pathway");
			Assert::AreEqual<uint64_t>(0, g.UnattributedPasses());
		}

		// C-P2 unit (RED on c9a7edae8: Registry::Note has no era argument). The re-read of a frame after an ahead-era reset is a
		// recompute after invalidation, not a duplicate; a second note in the SAME era still is (control on the same registry
		// and the same era); callers without an era (default 0) keep the old semantics.
		TEST_METHOD(SoakDetC5EraArgumentStartsAFreshCellOnlyInANewEra)
		{
			ComputeOnce::Registry r;
			ComputeOnce::Caller caller;
			caller.address = &r;
			caller.context = "look-ahead";
			const std::string unit = "analysis.tap12", variant = "private:source-look-ahead samples";
			r.Note(unit, variant, 100, caller, 1);
			r.Note(unit, variant, 101, caller, 1);
			r.Note(unit, variant, 100, caller, 2);
			r.Note(unit, variant, 101, caller, 2);
			std::vector<ComputeOnce::UnitRow> keep;
			const ComputeOnce::UnitRow* row = FindRow(r, unit, variant, keep);
			Assert::IsNotNull(row, L"the private row exists");
			Assert::AreEqual<uint64_t>(4, row->calls, L"every read is counted");
			Assert::AreEqual<uint64_t>(0, row->dupFrames, L"a re-read in a new era is not a duplicate");
			Assert::AreEqual<uint32_t>(1, row->maxPerFrame);
			r.Note(unit, variant, 101, caller, 2);
			row = FindRow(r, unit, variant, keep);
			Assert::AreEqual<uint64_t>(5, row->calls);
			Assert::AreEqual<uint64_t>(1, row->dupFrames, L"control: a second read in the same era is a duplicate");
			const std::string other = "U3", hex = ComputeOnce::detail::HexVariant(0);
			r.Note(other, hex, 7, caller);
			r.Note(other, hex, 7, caller);
			row = FindRow(r, other, hex, keep);
			Assert::IsNotNull(row);
			Assert::AreEqual<uint64_t>(1, row->dupFrames, L"default era: the old duplicate semantics are unchanged");
		}
	};
}
