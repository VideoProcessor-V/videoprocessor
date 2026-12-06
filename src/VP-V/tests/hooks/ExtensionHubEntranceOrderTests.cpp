// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// L2 Red-Team adversarial tests for ExtensionHub Entrance fill-owner ordering (commit 3c7212ca9):
// Product fill owners must observe Frame 1 during OnFrame(Entrance) and register their fills BEFORE
// SkeletonModule ("skeleton", SkeletonModule::kName) runs RunDeferredLive(c.seq), so Frame 1 compiles and uses its own
// fills on Frame 1 rather than spilling them onto Frame 2.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/host/RendererExtension.h>
#include "../../core/hub/ExtensionHub.h"

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ExtensionHubEntranceOrderTestsNs
{
	namespace
	{
		namespace RE = RendererExtension;
		namespace Hub = Vpv::Hub;

		struct HubTestScope
		{
			HubTestScope()
			{
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			~HubTestScope()
			{
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
		};

		struct FillRegistry
		{
			std::vector<std::string> callOrder;
			bool faceFillPopulated = false;
			bool focusFillPopulated = false;
			int64_t facePopulatedSeq = -1;
			int64_t focusPopulatedSeq = -1;
		};

		class FillOwnerModule : public Hub::ISkeletonModule
		{
		public:
			FillOwnerModule(const char* name, FillRegistry& reg, bool isFace, bool shouldPopulate = true)
				: name_(name), reg_(reg), isFace_(isFace), shouldPopulate_(shouldPopulate) {}

			bool returnsHandled = false;
			bool shouldThrow = false;

			const char* Name() const override
			{
				return name_.c_str();
			}

			bool OnFrame(RE::FrameContext& c) override
			{
				reg_.callOrder.push_back(name_);
				if (shouldThrow)
					throw 42;
				if (shouldPopulate_)
				{
					if (isFace_)
					{
						reg_.faceFillPopulated = true;
						reg_.facePopulatedSeq = c.seq;
					}
					else
					{
						reg_.focusFillPopulated = true;
						reg_.focusPopulatedSeq = c.seq;
					}
				}
				return returnsHandled;
			}

		private:
			std::string name_;
			FillRegistry& reg_;
			bool isFace_ = true;
			bool shouldPopulate_ = true;
		};

		class FillConsumerModule : public Hub::ISkeletonModule
		{
		public:
			FillConsumerModule(const char* name, FillRegistry& reg)
				: name_(name), reg_(reg) {}

			bool sawFaceOnFrame1 = false;
			bool sawFocusOnFrame1 = false;
			bool sawFaceOnFrame2 = false;
			bool sawFocusOnFrame2 = false;
			int64_t firstSeenFaceSeq = -1;

			const char* Name() const override
			{
				return name_.c_str();
			}

			bool OnFrame(RE::FrameContext& c) override
			{
				reg_.callOrder.push_back(name_);
				if (c.seq == 1)
				{
					sawFaceOnFrame1 = reg_.faceFillPopulated;
					sawFocusOnFrame1 = reg_.focusFillPopulated;
				}
				else if (c.seq == 2)
				{
					sawFaceOnFrame2 = reg_.faceFillPopulated;
					sawFocusOnFrame2 = reg_.focusFillPopulated;
				}
				if (reg_.faceFillPopulated && firstSeenFaceSeq < 0)
					firstSeenFaceSeq = c.seq;
				return false;
			}

		private:
			std::string name_;
			FillRegistry& reg_;
		};

		RE::FrameContext MakeFrameCtx(const void* host, RE::FramePhase phase, int64_t seq)
		{
			RE::FrameContext c;
			c.host = host;
			c.phase = phase;
			c.seq = seq;
			c.nextSeq = seq + 1;
			c.generation = 1;
			return c;
		}
	}

	TEST_CLASS(ExtensionHubEntranceOrderTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FillOwnersRunBeforeSkeletonModuleAtEntrance)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FillOwnersRunBeforeSkeletonModuleAtEntrance)
		{
			HubTestScope scope;
			Hub::ExtensionHub& hub = Hub::ExtensionHub::Instance();
			int host = 0;

			// Protected leg: register "skeleton" FIRST (mirroring production bootstrap), then
			// register fill owners AFTER it. On FramePhase::Entrance, fill owners MUST run before
			// "skeleton" so Frame 1 sees the populated fills on Frame 1 (not deferred to Frame 2).
			{
				FillRegistry reg;
				auto* skeleton = new FillConsumerModule("skeleton", reg);
				auto* faceOwner = new FillOwnerModule("owner.face_mask", reg, true);
				auto* focusOwner = new FillOwnerModule("owner.focus_map", reg, false);
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(skeleton));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(faceOwner));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(focusOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 1);
				hub.OnFrame(f1);

				const std::vector<std::string> expectedOrder = {
					"owner.face_mask", "owner.focus_map", "skeleton"
				};
				Assert::IsTrue(expectedOrder == reg.callOrder,
					L"At Entrance, all fill owners must run before skeleton despite registration order");
				Assert::IsTrue(skeleton->sawFaceOnFrame1,
					L"skeleton must see face fill populated on Frame 1 (not deferred to Frame 2)");
				Assert::IsTrue(skeleton->sawFocusOnFrame1,
					L"skeleton must see focus fill populated on Frame 1 (not deferred to Frame 2)");
				Assert::AreEqual<int64_t>(1, skeleton->firstSeenFaceSeq,
					L"first frame where skeleton sees the fill must be Frame 1");
			}

			// Negative control 1 (same hub, same registration order, non-Entrance fan-out phase CollectHooks):
			// without Entrance deferral, skeleton runs FIRST in registration order, misses the fill
			// on Frame 1, and only sees it on Frame 2.
			{
				hub.ResetModulesForTesting();
				FillRegistry reg;
				auto* skeleton = new FillConsumerModule("skeleton", reg);
				auto* faceOwner = new FillOwnerModule("owner.face_mask", reg, true);
				auto* focusOwner = new FillOwnerModule("owner.focus_map", reg, false);
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(skeleton));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(faceOwner));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(focusOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::CollectHooks, 1);
				hub.OnFrame(f1);
				const std::vector<std::string> expectedCollectOrder = {
					"skeleton", "owner.face_mask", "owner.focus_map"
				};
				Assert::IsTrue(expectedCollectOrder == reg.callOrder,
					L"negative control: non-Entrance phase preserves registration order");
				Assert::IsFalse(skeleton->sawFaceOnFrame1,
					L"negative control: without Entrance deferral, Frame 1 misses fill populated by later owner");

				RE::FrameContext f2 = MakeFrameCtx(&host, RE::FramePhase::CollectHooks, 2);
				hub.OnFrame(f2);
				Assert::IsTrue(skeleton->sawFaceOnFrame2,
					L"negative control: without Entrance deferral, consumer sees the fill deferred to Frame 2");
				Assert::AreEqual<int64_t>(2, skeleton->firstSeenFaceSeq);
			}

			// Negative control 2 (regular non-skeleton consumer registered FIRST during Entrance):
			// verifies the harness catches Frame-1 miss vs Frame-2 deferral on Entrance itself when a
			// module is NOT "skeleton".
			{
				hub.ResetModulesForTesting();
				FillRegistry reg;
				auto* nonSkeleton = new FillConsumerModule("other.consumer", reg);
				auto* faceOwner = new FillOwnerModule("owner.face_mask", reg, true);
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(nonSkeleton));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(faceOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 1);
				hub.OnFrame(f1);
				Assert::IsFalse(nonSkeleton->sawFaceOnFrame1,
					L"negative control: non-skeleton module registered first runs before fill owner on Frame 1");

				RE::FrameContext f2 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 2);
				hub.OnFrame(f2);
				Assert::IsTrue(nonSkeleton->sawFaceOnFrame2,
					L"negative control: non-skeleton consumer only observes fill on Frame 2");
				Assert::AreEqual<int64_t>(2, nonSkeleton->firstSeenFaceSeq);
			}

			// Negative control 3 ("control.skeleton" is the manifest slot string, NOT SkeletonModule::kName):
			// proves "control.skeleton" is NOT deferred at Entrance (only "skeleton" is deferred).
			{
				hub.ResetModulesForTesting();
				FillRegistry reg;
				auto* wrongName = new FillConsumerModule("control.skeleton", reg);
				auto* faceOwner = new FillOwnerModule("owner.face_mask", reg, true);
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(wrongName));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(faceOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 1);
				hub.OnFrame(f1);
				const std::vector<std::string> expectedWrongOrder = {
					"control.skeleton", "owner.face_mask"
				};
				Assert::IsTrue(expectedWrongOrder == reg.callOrder,
					L"negative control: control.skeleton must NOT be deferred at Entrance");
				Assert::IsFalse(wrongName->sawFaceOnFrame1,
					L"negative control: control.skeleton runs before fill owner and misses Frame 1 fill");

				RE::FrameContext f2 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 2);
				hub.OnFrame(f2);
				Assert::IsTrue(wrongName->sawFaceOnFrame2,
					L"negative control: control.skeleton only sees the fill on Frame 2");
				Assert::AreEqual<int64_t>(2, wrongName->firstSeenFaceSeq);
			}
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(SkeletonModuleStillRunsAfterFillOwnersWhenEarlierOwnerHandlesOrThrows)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(SkeletonModuleStillRunsAfterFillOwnersWhenEarlierOwnerHandlesOrThrows)
		{
			HubTestScope scope;
			Hub::ExtensionHub& hub = Hub::ExtensionHub::Instance();
			int host = 0;

			// Protected leg: an earlier fill owner throwing and another returning true must not prevent
			// skeleton from running last at Entrance and observing the Frame-1 fill.
			{
				FillRegistry reg;
				auto* skeleton = new FillConsumerModule("skeleton", reg);
				auto* throwingOwner = new FillOwnerModule("owner.throws", reg, false);
				throwingOwner->shouldThrow = true;
				auto* handlingOwner = new FillOwnerModule("owner.handles", reg, true);
				handlingOwner->returnsHandled = true;

				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(skeleton));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(throwingOwner));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(handlingOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 1);
				const bool handled = hub.OnFrame(f1);
				Assert::IsTrue(handled, L"Entrance must report handled=true when a fill owner returns true");

				const std::vector<std::string> expectedOrder = {
					"owner.throws", "owner.handles", "skeleton"
				};
				Assert::IsTrue(expectedOrder == reg.callOrder,
					L"skeleton must still run after throwing and returning-true fill owners");
				Assert::IsTrue(skeleton->sawFaceOnFrame1,
					L"skeleton must still observe the Frame-1 fill after earlier owner threw/handled");
			}

			// Negative control: when the fill owner is inert (does not populate), skeleton sees false.
			{
				hub.ResetModulesForTesting();
				FillRegistry reg;
				auto* skeleton = new FillConsumerModule("skeleton", reg);
				auto* inertOwner = new FillOwnerModule("owner.inert", reg, true, false);
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(skeleton));
				hub.AddModule(std::unique_ptr<Hub::ISkeletonModule>(inertOwner));

				RE::FrameContext f1 = MakeFrameCtx(&host, RE::FramePhase::Entrance, 1);
				hub.OnFrame(f1);
				Assert::IsFalse(skeleton->sawFaceOnFrame1,
					L"negative control: inert owner leaves fill unpopulated on Frame 1");
			}
		}
	};
}
