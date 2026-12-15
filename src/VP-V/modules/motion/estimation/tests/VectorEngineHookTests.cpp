// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// M2 P5a-5: the matcher estimate's K4 pre-estimate hook (VectorEngine::Estimate) and IVectorEngine
// (vpv.vector_engine.v1) answered from today's state. Pure CPU: a fake matcher records every call the engine makes
// on it, so the tests pin that with no hook - and with a hook that binds nothing (camera guidance all off) - the
// matcher sees exactly the call sequence it saw before P5a-5 (its Estimate, nothing bound before it). No GPU.
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

#include <VP-V/modules/motion/estimation/MotionAheadProducer.h>
#include <VP-V/modules/motion/estimation/VectorEngine.h>
#include <VP-V/modules/motion/estimation/VectorEngineExtension.h>
#include <VP-V/modules/motion/estimation/VectorEngineHost.h>
#include <VP-V/core/hub/ExtensionHub.h>
#include <VP-V/modules/motion/estimation/VectorEngineInterface.h>
#include <VP-V/host/RendererExtension.h>

#include <VP-V/core/Indicator.h>

#include <memory>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;
using namespace VpMotion;

namespace VectorEngineHookTest
{
	namespace
	{
		// P5a-rest: the recorded invalidation sink calls (host key, cause).
		std::vector<std::pair<const void*, MotionValidity::Cause>>& SinkCalls()
		{
			static std::vector<std::pair<const void*, MotionValidity::Cause>> calls;
			return calls;
		}
		void RecordSink(const void* host, MotionValidity::Cause cause) { SinkCalls().emplace_back(host, cause); }

		// The matcher surface the engine's Estimate touches (MotionWarp's names and shapes). `calls` records the calls
		// that change what the matcher does (bind, estimate); `reads` the read-only queries.
		struct FakeMatcher
		{
			struct CameraGuidanceUse
			{
				bool modelGlobal = false, staticFromModel = false, matcherSkipped = false, narrowPass = false, e1Pass = false,
					fadeNormalised = false;
				bool narrowDroppedEngine = false;
				bool e1DroppedEngine = false;
				const char* rejected = "";
				const char* gpuNotApplied = "";
			};
			std::vector<std::string>* calls = nullptr;
			int reads = 0;
			CameraGuidanceUse use;
			pl_tex counts = reinterpret_cast<pl_tex>(0x1);   // never dereferenced
			void SetCameraGuidance(std::shared_ptr<const CameraModel::GuidanceFrame> g) { calls->push_back(g ? "bind" : "bind-null"); }
			CameraGuidanceUse CameraGuidanceUsed() const { ++const_cast<FakeMatcher*>(this)->reads; return use; }
			pl_tex CameraGuidanceCounts() const { ++const_cast<FakeMatcher*>(this)->reads; return counts; }
		};

		struct RecordingHook : IPreEstimateHook
		{
			std::vector<std::string>* calls = nullptr;
			bool bind = false;
			bool throwBefore = false, throwAfter = false;
			EstimateContext ctx;
			uint64_t afterSeq = 0;
			bool afterUsed = true;
			pl_tex afterCounts = reinterpret_cast<pl_tex>(0x2);
			EstimateOutcome afterOutcome;   // the whole outcome of the last AfterEstimate
			int afterCalls = 0;
			void BeforeEstimate(const EstimateContext& c, IGuidanceSink& sink) override
			{
				calls->push_back("before");
				ctx = c;
				if (bind)
					sink.SetCameraGuidance(std::make_shared<CameraModel::GuidanceFrame>());
				if (throwBefore)
					throw std::runtime_error("before failed");
			}
			void AfterEstimate(uint64_t pairSeq, const EstimateOutcome& outcome) override
			{
				calls->push_back("after");
				if (throwAfter)
					throw std::runtime_error("after failed");
				afterSeq = pairSeq;
				afterUsed = outcome.guidanceUsed;
				afterCounts = outcome.countsTex;
				afterOutcome = outcome;
				++afterCalls;
			}
		};

		struct FakeView : IMatcherView
		{
			pl_tex field = nullptr;
			pl_tex trust = nullptr;
			pl_tex bwd = nullptr;
			uint64_t from = 0;
			bool global = false;
			pl_tex snapField = nullptr;
			pl_tex snapTrust = nullptr;
			pl_tex snapBwd = nullptr;
			uint64_t snapFrom = 0;
			uint64_t snapTo = 0;
			pl_tex LiveField() const override { return field; }
			uint64_t LiveFieldFrom() const override { return from; }
			bool MatcherGlobalFromEngine() const override { return global; }
			pl_tex LiveTrust() const override { return trust; }
			pl_tex LiveBwd() const override { return bwd; }
			pl_tex SnapFieldAt(int slot) const override { return slot == 0 ? snapField : nullptr; }
			uint64_t SnapFieldFromAt(int slot) const override { return slot == 0 ? snapFrom : 0; }
			uint64_t SnapFieldToAt(int slot) const override { return slot == 0 ? snapTo : 0; }
			pl_tex SnapTrustAt(int slot) const override { return slot == 0 ? snapTrust : nullptr; }
			pl_tex SnapBwdAt(int slot) const override { return slot == 0 ? snapBwd : nullptr; }
		};

		// F2: a matcher view whose last Estimate was (or was not) seeded by the optical-flow engine.
		struct SeedView : FakeView
		{
			bool seeded = true;
			bool skipped = false;   // with seeded false: the pair's searches were skipped (a cut)
			Seed seed;
			bool LiveSeed(Seed& out) const override
			{
				out = Seed();
				if (!seeded)
				{
					out.skipped = skipped;
					return false;
				}
				out = seed;
				return true;
			}
		};

		// The fallback decisions the engine handed to the renderer's registry (the syncFallback argument).
		std::vector<FallbackCatalog::Decision> g_decisions;

		struct GlobalDecisionsResetGuard
		{
			GlobalDecisionsResetGuard() { g_decisions.clear(); SinkCalls().clear(); }
			~GlobalDecisionsResetGuard() { g_decisions.clear(); SinkCalls().clear(); }
		};

		struct PreEstimateHookGuard
		{
			VectorEngine& engine;
			PreEstimateHookGuard(VectorEngine& e, IPreEstimateHook* h) : engine(e) { engine.SetPreEstimateHook(h); }
			~PreEstimateHookGuard() { engine.SetPreEstimateHook(nullptr); }
		};

		struct EstimateFieldViewGuard
		{
			VectorEngine& engine;
			EstimateFieldViewGuard(VectorEngine& e, const IMatcherView* v) : engine(e) { engine.BindMatcher(v); }
			~EstimateFieldViewGuard() { engine.BindMatcher(nullptr); }
		};

		// Runs one estimate the way RunDejudderEstimate does and returns the matcher-side call sequence.
		std::vector<std::string> RunOne(VectorEngine& engine, FakeMatcher& matcher, bool hookable, bool result = true,
			uint64_t a = 5, uint64_t b = 6, bool ahead = false)
		{
			std::vector<std::string> calls;
			matcher.calls = &calls;
			const bool done = engine.Estimate(a, b, ahead, 24.0, engine.motionValidity.Epoch(), hookable, matcher,
				[&]() { calls.push_back("estimate"); return result; },
				[](const FallbackCatalog::Decision& d) { g_decisions.push_back(d); });
			Assert::AreEqual(result, done, L"the estimate's result passes through unchanged");
			return calls;
		}
	}

	TEST_CLASS(VectorEngineHookTests)
	{
	public:
		// Today (no hook registered; always so with camera guidance off): the matcher's Estimate only.
		TEST_METHOD(NullHookLeavesTheMatcherCallSequenceUnchanged)
		{
			GlobalDecisionsResetGuard resetGuard;
			VectorEngine engine;
			FakeMatcher matcher;
			Assert::IsFalse(engine.PreEstimateHooked());
			const std::vector<std::string> calls = RunOne(engine, matcher, true);
			Assert::AreEqual<size_t>(1, calls.size());
			Assert::AreEqual(std::string("estimate"), calls[0]);
			Assert::AreEqual(0, matcher.reads, L"no guidance query without a hook");
			Assert::IsTrue(g_decisions.empty(), L"no fallback registry call without a hook");
			Assert::AreEqual<size_t>(1, RunOne(engine, matcher, true, false).size(), L"a failed estimate: the same");
		}

		// A hook that binds nothing (camera guidance all off): the matcher still sees only its Estimate, in the same
		// place; the hook is told nothing was used and gets no counts texture.
		TEST_METHOD(AllOffHookLeavesTheMatcherCallSequenceUnchanged)
		{
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			VectorEngine engine;
			FakeMatcher matcher;
			PreEstimateHookGuard hookGuard(engine, &hook);
			Assert::IsTrue(engine.PreEstimateHooked());
			const std::vector<std::string> calls = RunOne(engine, matcher, true);
			Assert::AreEqual<size_t>(1, calls.size());
			Assert::AreEqual(std::string("estimate"), calls[0], L"nothing bound before the estimate");
			Assert::AreEqual<size_t>(2, hookCalls.size());
			Assert::AreEqual(std::string("before"), hookCalls[0]);
			Assert::AreEqual(std::string("after"), hookCalls[1]);
			Assert::IsFalse(hook.afterUsed);
			Assert::IsTrue(hook.afterCounts == nullptr, L"no counts texture when no guidance ran");
			Assert::AreEqual<uint64_t>(6, hook.afterSeq);
			engine.SetPreEstimateHook(nullptr);
			Assert::IsFalse(engine.PreEstimateHooked());
		}

		// The warm-up's dummy A -> A estimate never reaches the hook.
		TEST_METHOD(TheWarmUpEstimateIsNeverHooked)
		{
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			hook.bind = true;
			VectorEngine engine;
			FakeMatcher matcher;
			PreEstimateHookGuard hookGuard(engine, &hook);
			const std::vector<std::string> calls = RunOne(engine, matcher, false, true, 0, 0);
			Assert::AreEqual<size_t>(1, calls.size());
			Assert::IsTrue(hookCalls.empty());
			Assert::AreEqual(0, matcher.reads);
		}

		// The guidance the hook binds reaches the matcher (1:1 SetCameraGuidance) right before its Estimate, with the
		// pair's context; what the guided Estimate did comes back right after.
		TEST_METHOD(BoundGuidanceReachesTheMatcherRightBeforeItsEstimate)
		{
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			hook.bind = true;
			VectorEngine engine;
			FakeMatcher matcher;
			matcher.use.narrowPass = true;
			PreEstimateHookGuard hookGuard(engine, &hook);
			const std::vector<std::string> calls = RunOne(engine, matcher, true, true, 10, 12, true);
			Assert::AreEqual<size_t>(2, calls.size());
			Assert::AreEqual(std::string("bind"), calls[0]);
			Assert::AreEqual(std::string("estimate"), calls[1]);
			Assert::AreEqual<uint64_t>(12, hook.ctx.pairSeq, L"pairSeq = the pair's later frame");
			Assert::AreEqual<uint64_t>(10, hook.ctx.fromSeq, L"fromSeq = the pair's earlier frame");
			Assert::IsTrue(hook.ctx.ahead);
			Assert::AreEqual(2.0 / 24.0, hook.ctx.nextPairSeconds, 1e-12, L"two source periods at 24 Hz");
			Assert::IsTrue(hook.afterUsed);
			Assert::IsTrue(hook.afterCounts == matcher.counts, L"the counts texture of the guided passes");
			matcher.use.rejected = "stale guide";
			RunOne(engine, matcher, true);
			Assert::IsFalse(hook.afterUsed, L"rejected guidance is not used");
			Assert::IsTrue(hook.afterCounts == nullptr);
		}

		// M2 P5a-out: the outcome struct carries the matcher's report to the hook (guidanceUsed, narrowIdle, rejection,
		// countsTex; gpuMs is unknown = -1 today); absent values on a quiet matcher; an estimate that throws gives an
		// all-absent outcome; and with no hook the matcher is not queried and no outcome is built.
		TEST_METHOD(TheOutcomeFieldsReachTheHookAndNoHookIsUnchanged)
		{
			{
				VectorEngine engine;
				FakeMatcher matcher;
				RunOne(engine, matcher, true);
				Assert::AreEqual(0, matcher.reads, L"no hook: no matcher query for an outcome");
			}
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			VectorEngine engine;
			FakeMatcher matcher;
			PreEstimateHookGuard hookGuard(engine, &hook);

			RunOne(engine, matcher, true);   // quiet matcher: every field is its absent value
			Assert::AreEqual(1, hook.afterCalls);
			Assert::IsFalse(hook.afterOutcome.guidanceUsed);
			Assert::IsFalse(hook.afterOutcome.narrowIdle);
			Assert::IsTrue(hook.afterOutcome.rejection == nullptr, L"the matcher's empty string is reported as absent");
			Assert::AreEqual(-1.0, hook.afterOutcome.gpuMs, L"no per-estimate GPU time exists: unknown");
			Assert::IsTrue(hook.afterOutcome.countsTex == nullptr);

			matcher.use.narrowPass = true;       // a narrow pass ran...
			matcher.use.narrowDroppedEngine = true;   // ...planned, but the engine replaced the searches
			RunOne(engine, matcher, true);
			Assert::AreEqual(2, hook.afterCalls);
			Assert::IsTrue(hook.afterOutcome.guidanceUsed);
			Assert::IsTrue(hook.afterOutcome.narrowIdle, L"narrowDroppedEngine reaches the hook as narrowIdle");
			Assert::IsTrue(hook.afterOutcome.rejection == nullptr);
			Assert::IsTrue(hook.afterOutcome.countsTex == matcher.counts);
			Assert::AreEqual(-1.0, hook.afterOutcome.gpuMs);

			static const char kReason[] = "camera guidance: texture upload failed";
			matcher.use.rejected = kReason;
			RunOne(engine, matcher, true);
			Assert::AreEqual(3, hook.afterCalls);
			Assert::IsFalse(hook.afterOutcome.guidanceUsed, L"a rejection means not used");
			Assert::IsTrue(hook.afterOutcome.rejection == kReason, L"the matcher's static string, not a copy");
			Assert::IsTrue(hook.afterOutcome.countsTex == nullptr);

			// An estimate that throws: AfterEstimate still runs, with every field absent, and the throw is rethrown.
			matcher.use.rejected = "";
			std::vector<std::string> calls;
			matcher.calls = &calls;
			bool rethrown = false;
			try
			{
				engine.Estimate(5, 6, false, 24.0, engine.motionValidity.Epoch(), true, matcher,
					[&]() -> bool { throw std::runtime_error("estimate failed"); },
					[](const FallbackCatalog::Decision&) {});
			}
			catch (const std::runtime_error&) { rethrown = true; }
			Assert::IsTrue(rethrown);
			Assert::AreEqual(4, hook.afterCalls);
			Assert::IsFalse(hook.afterOutcome.guidanceUsed);
			Assert::IsFalse(hook.afterOutcome.narrowIdle);
			Assert::IsTrue(hook.afterOutcome.rejection == nullptr);
			Assert::AreEqual(-1.0, hook.afterOutcome.gpuMs);
			Assert::IsTrue(hook.afterOutcome.countsTex == nullptr);
			engine.SetPreEstimateHook(nullptr);
		}

		// IVectorEngine with nothing estimated, or no matcher bound: every answer is the documented "absent" value.
		TEST_METHOD(TheEngineAnswersAbsentWithoutALiveField)
		{
			VectorEngine engine;
			VerifiedField field;
			GlobalVec global;
			FlowView flow;
			Assert::AreEqual<uint64_t>(0, engine.LatestVerifiedFieldSeq());
			Assert::IsFalse(engine.FieldOf(6, field));
			Assert::AreEqual(1.0f, engine.FieldScale());
			Assert::IsFalse(engine.GlobalFromEngine());
			Assert::IsFalse(engine.EngineGlobal(6, global));
			Assert::IsTrue(engine.PairSpansSlip(5, 6), L"unknown = a slip (conservative)");
			Assert::IsFalse(engine.FlowIsCpuResident());
			Assert::IsFalse(engine.FlowOf(6, flow));
			Assert::IsFalse(engine.RefinedFieldAvailable());
			uint64_t ticket = 7;
			Assert::IsTrue(engine.SubmitLongPair(nullptr, nullptr, nullptr, 1, 9, ticket) == LongPairResult::Unavailable);
			FakeMatcher matcher;
			RunOne(engine, matcher, true);   // estimated, but no matcher view bound
			Assert::IsFalse(engine.FieldOf(6, field));
		}

		// The live matcher field of the last estimate, while the live outputs hold that pair in the current epoch.
		TEST_METHOD(TheLiveFieldIsTheVerifiedFieldUntilItIsReplacedOrInvalidated)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t tex{};
			tex.params.w = 120;
			tex.params.h = 68;
			FakeView view;
			view.field = &tex;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &view);
			FakeMatcher matcher;
			RunOne(engine, matcher, true, true, 5, 6);
			view.from = 5;
			VerifiedField field;
			Assert::IsTrue(engine.FieldOf(6, field));
			Assert::AreEqual<uint64_t>(6, engine.LatestVerifiedFieldSeq());
			Assert::AreEqual<uint64_t>(5, field.pairFrom);
			Assert::AreEqual<uint64_t>(6, field.pairTo);
			Assert::IsTrue(field.fwd == &tex);
			Assert::IsTrue(field.bwd == nullptr);
			Assert::AreEqual(120, field.gridW);
			Assert::AreEqual(68, field.gridH);
			Assert::AreEqual(16, field.blockSize);
			Assert::IsFalse(engine.FieldOf(5, field), L"only the live pair");
			Assert::IsFalse(engine.PairSpansSlip(5, 6));
			Assert::IsTrue(engine.PairSpansSlip(4, 6), L"before the first estimate of this epoch: unknown");
			view.from = 0;   // the live outputs are being replaced (or the matcher was released)
			Assert::IsFalse(engine.FieldOf(6, field));
			Assert::AreEqual<uint64_t>(0, engine.LatestVerifiedFieldSeq());
			view.from = 5;
			const uint64_t era = engine.FieldEra();
			engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			Assert::AreNotEqual(era, engine.FieldEra(), L"an invalidation starts a new field era");
			Assert::IsFalse(engine.FieldOf(6, field), L"vectors of an older epoch are never served");
			Assert::IsTrue(engine.PairSpansSlip(5, 6));
			engine.BindMatcher(nullptr);
		}

		// The optical-flow engine's whole-frame motion of the pair, in source px; unusable (z >= 0.9) = absent.
		TEST_METHOD(TheEngineGlobalIsTheProducersWholeFrameMotionInSourcePixels)
		{
			VectorEngine engine;
			const float usable[4] = { 1.5f, -0.5f, 0.2f, 1.0f };
			engine.NoteEngineGlobal(5, 6, usable, 1);   // one halving: 16 source px per engine cell
			GlobalVec g;
			Assert::IsTrue(engine.EngineGlobal(6, g));
			Assert::IsTrue(g.valid);
			Assert::AreEqual(24.0, g.x, 1e-9);
			Assert::AreEqual(-8.0, g.y, 1e-9);
			Assert::IsFalse(engine.EngineGlobal(7, g), L"another pair");
			const float unclear[4] = { 1.5f, -0.5f, 0.95f, 1.0f };
			engine.NoteEngineGlobal(6, 7, unclear, 1);
			Assert::IsFalse(engine.EngineGlobal(7, g));
			engine.NoteEngineGlobal(7, 8, nullptr, 1);
			Assert::IsFalse(engine.EngineGlobal(8, g), L"no producer pair");
		}

		// Query("vpv.vector_engine.v1") answers the directory; a renderer's engine is found under its host key while it
		// exists.
		TEST_METHOD(TheDirectoryFindsEachRenderersEngineByHost)
		{
			int hostA = 0, hostB = 0;
			VectorEngineExtension extension;
			IVectorEngineDirectory* directory = static_cast<IVectorEngineDirectory*>(extension.Query(kVectorEngineQueryId));
			Assert::IsTrue(directory == &VectorEngine::Directory());
			Assert::IsTrue(extension.Query("vpv.camera.v1") == nullptr);
			Assert::IsTrue(extension.Query(nullptr) == nullptr);
			{
				VectorEngine a(&hostA);
				Assert::IsTrue(directory->EngineFor(&hostA) == static_cast<IVectorEngine*>(&a));
				Assert::IsTrue(directory->EngineFor(&hostB) == nullptr);
				{
					VectorEngine b(&hostB);
					Assert::IsTrue(directory->EngineFor(&hostB) == static_cast<IVectorEngine*>(&b));
				}
				Assert::IsTrue(directory->EngineFor(&hostB) == nullptr, L"unregistered at destruction");
			}
			Assert::IsTrue(directory->EngineFor(&hostA) == nullptr);
			VectorEngine unbound;
			Assert::IsTrue(directory->EngineFor(nullptr) == nullptr, L"a default-constructed engine is not registered");
		}
	
		// F2: a throwing hook never stops the estimate. BeforeEstimate throwing = the guidance it bound is cleared and
		// the plain estimate runs (AfterEstimate skipped); AfterEstimate throwing is contained. Each failure is counted
		// and shown ("vector_engine_hook"), released after 8 clean hooked estimates.
		TEST_METHOD(AThrowingHookIsContainedAndVisible)
		{
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			hook.bind = true;
			hook.throwBefore = true;
			VectorEngine engine;
			FakeMatcher matcher;
			PreEstimateHookGuard hookGuard(engine, &hook);
			std::vector<std::string> calls = RunOne(engine, matcher, true);
			Assert::AreEqual<size_t>(3, calls.size());
			Assert::AreEqual(std::string("bind"), calls[0]);
			Assert::AreEqual(std::string("bind-null"), calls[1], L"the guidance is cleared before the plain estimate");
			Assert::AreEqual(std::string("estimate"), calls[2]);
			Assert::AreEqual<size_t>(1, hookCalls.size(), L"AfterEstimate is skipped when BeforeEstimate failed");
			Assert::AreEqual<unsigned long long>(1, engine.PreEstimateHookFailures());
			Assert::IsFalse(g_decisions.empty());
			Assert::AreEqual(std::string("vector_engine_hook"), g_decisions.back().id);
			Assert::IsTrue(g_decisions.back().engaged);
			Assert::IsTrue(g_decisions.back().reason.find("before failed") != std::string::npos);

			hook.throwBefore = false;
			hook.throwAfter = true;
			hookCalls.clear();
			calls = RunOne(engine, matcher, true);
			Assert::AreEqual(std::string("estimate"), calls.back());
			Assert::AreEqual<size_t>(2, hookCalls.size());
			Assert::AreEqual<unsigned long long>(2, engine.PreEstimateHookFailures());
			Assert::IsTrue(g_decisions.back().engaged);

			hook.throwAfter = false;
			for (int i = 0; i < 7; ++i)
				RunOne(engine, matcher, true);
			Assert::IsTrue(g_decisions.back().engaged, L"held for 7 clean estimates");
			RunOne(engine, matcher, true);
			Assert::IsFalse(g_decisions.back().engaged, L"released after 8");
			Assert::AreEqual<unsigned long long>(2, engine.PreEstimateHookFailures());
			engine.SetPreEstimateHook(nullptr);
		}

		// F2: an exception from the estimate itself still reaches the caller (as before); the hook is told nothing was used.
		TEST_METHOD(AThrowingEstimateIsRethrownAfterTheHookIsTold)
		{
			GlobalDecisionsResetGuard resetGuard;
			std::vector<std::string> hookCalls;
			RecordingHook hook;
			hook.calls = &hookCalls;
			VectorEngine engine;
			FakeMatcher matcher;
			PreEstimateHookGuard hookGuard(engine, &hook);
			std::vector<std::string> calls;
			matcher.calls = &calls;
			bool threw = false;
			try
			{
				engine.Estimate(5, 6, false, 24.0, engine.motionValidity.Epoch(), true, matcher,
					[]() -> bool { throw std::runtime_error("estimate failed"); },
					[](const FallbackCatalog::Decision& d) { g_decisions.push_back(d); });
			}
			catch (const std::runtime_error&) { threw = true; }
			Assert::IsTrue(threw);
			Assert::AreEqual<size_t>(2, hookCalls.size());
			Assert::AreEqual(std::string("after"), hookCalls[1]);
			Assert::IsFalse(hook.afterUsed);
			Assert::IsTrue(hook.afterCounts == nullptr);
			engine.SetPreEstimateHook(nullptr);
		}

		// F3: an invalidation that lands between the pair's choice and the record: the field is never served as current.
		TEST_METHOD(AnInvalidationDuringTheEstimateIsNeverRecordedAsCurrent)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t tex{};
			tex.params.w = 8;
			tex.params.h = 8;
			FakeView view;
			view.field = &tex;
			view.from = 5;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &view);
			FakeMatcher matcher;
			std::vector<std::string> calls;
			matcher.calls = &calls;
			const uint64_t chosen = engine.motionValidity.Epoch();
			engine.Estimate(5, 6, false, 24.0, chosen, true, matcher,
				[&]() { engine.motionValidity.Invalidate(MotionValidity::Cause::Gap); return true; },
				[](const FallbackCatalog::Decision& d) { g_decisions.push_back(d); });
			VerifiedField field;
			Assert::IsFalse(engine.FieldOf(6, field));
			Assert::AreEqual<uint64_t>(0, engine.LatestVerifiedFieldSeq());
			Assert::IsTrue(engine.PairSpansSlip(5, 6));
			RunOne(engine, matcher, true, true, 5, 6);   // the next estimate in the new epoch is recorded
			Assert::IsTrue(engine.FieldOf(6, field));
			engine.BindMatcher(nullptr);
		}

		// F5: the last 16 pairs' engine global stay answerable (the link asks a frame or so later).
		TEST_METHOD(TheEngineGlobalOfRecentPairsStaysAnswerable)
		{
			VectorEngine engine;
			const float g[4] = { 1.0f, 2.0f, 0.1f, 1.0f };
			engine.NoteEngineGlobal(5, 6, g, 0);
			engine.NoteEngineGlobal(6, 7, g, 0);
			GlobalVec out;
			Assert::IsTrue(engine.EngineGlobal(6, out), L"one pair later");
			Assert::AreEqual(8.0, out.x, 1e-9);
			Assert::AreEqual(16.0, out.y, 1e-9);
			for (uint64_t k = 7; k < 7 + 16; ++k)
				engine.NoteEngineGlobal(k, k + 1, g, 0);
			Assert::IsFalse(engine.EngineGlobal(6, out), L"overwritten after 16 newer pairs");
			Assert::IsTrue(engine.EngineGlobal(22, out));
		}

		// F6: FieldOf carries the bound Indicator's stamp of the pair's later frame; unbound, the default stamp.
		TEST_METHOD(TheVerifiedFieldCarriesTheIndicatorStamp)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t tex{};
			tex.params.w = 8;
			tex.params.h = 8;
			FakeView view;
			view.field = &tex;
			view.from = 5;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &view);
			struct ValidityUnbindGuard { VectorEngine& e; ~ValidityUnbindGuard() { e.motionValidity.Unbind(); } } unbindGuard{ engine };
			FakeMatcher matcher;
			RunOne(engine, matcher, true, true, 5, 6);
			VerifiedField field;
			Assert::IsTrue(engine.FieldOf(6, field));
			Assert::AreEqual<uint32_t>(0, field.stamp.era, L"unbound: the default stamp");
			const std::shared_ptr<VpIndicator::Indicator> ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			ind->Seal(6);
			engine.motionValidity.Bind(ind);
			Assert::IsTrue(engine.FieldOf(6, field));
			const VpIndicator::Stamp expected = ind->StampOf(6);
			Assert::AreEqual(expected.era, field.stamp.era);
			Assert::AreNotEqual<uint32_t>(0, field.stamp.era);
			Assert::IsTrue(VpIndicator::SameFor(expected, field.stamp, ~VpIndicator::CounterMask(0)));
			engine.motionValidity.Unbind();
			engine.BindMatcher(nullptr);
		}

		// P5a-rest (items j, k; R9): the renderer's queue events reach its own invalidation request with the causes the
		// direct calls used, in the order raised; a gap stores its detail first (null too, as the old dequeue code did),
		// other causes leave it; Flush / Drop request nothing; an unknown host requests nothing.
		TEST_METHOD(QueueEventsRequestTheOldInvalidationCausesInOrder)
		{
			GlobalDecisionsResetGuard resetGuard;
			int host = 0, other = 0;
			VectorEngine engine(&host, &RecordSink);
			VectorEngineExtension extension;
			auto raise = [&](RendererExtension::QueueEvent kind, const void* key, const char* text) {
				RendererExtension::QueueFacts f;
				f.host = key;
				f.kind = kind;
				f.text = text;
				extension.OnQueue(f);
			};
			using QE = RendererExtension::QueueEvent;
			raise(QE::Reset, &host, nullptr);
			raise(QE::LiveQueueReset, &host, nullptr);
			raise(QE::Gap, &host, "missed frames");
			Assert::AreEqual(std::string("missed frames"), std::string(engine.motionGapDetail.load()));
			raise(QE::Discontinuity, &host, nullptr);
			raise(QE::FormatChange, &host, nullptr);
			Assert::AreEqual(std::string("missed frames"), std::string(engine.motionGapDetail.load()), L"only a gap stores the detail");
			raise(QE::Flush, &host, "renderer reset");
			raise(QE::Drop, &host, nullptr);
			raise(QE::Gap, &other, "not ours");
			raise(QE::Gap, &host, nullptr);
			Assert::IsTrue(engine.motionGapDetail.load() == nullptr, L"a gap without a cause stores null");
			const std::vector<MotionValidity::Cause> expected = { MotionValidity::Cause::Resync, MotionValidity::Cause::QueueReset,
				MotionValidity::Cause::Gap, MotionValidity::Cause::Seek, MotionValidity::Cause::SourceFormatChange,
				MotionValidity::Cause::Gap };
			Assert::AreEqual(expected.size(), SinkCalls().size());
			for (size_t i = 0; i < expected.size(); ++i)
			{
				Assert::IsTrue(SinkCalls()[i].first == &host, L"the sink gets the engine's host key");
				Assert::IsTrue(SinkCalls()[i].second == expected[i]);
			}
			Assert::IsFalse(VectorEngine::RequestInvalidationFor(nullptr, MotionValidity::Cause::Gap, nullptr));
			Assert::IsFalse(VectorEngine::RequestInvalidationFor(&other, MotionValidity::Cause::Gap, nullptr));
		}

		// Without a sink (tests, a host that gives none) the engine's own validity state takes the request.
		TEST_METHOD(AQueueEventWithoutASinkMovesTheEnginesOwnEpoch)
		{
			int host = 0;
			VectorEngine engine(&host);
			const uint64_t before = engine.motionValidity.Epoch();
			Assert::IsTrue(VectorEngine::RequestInvalidationFor(&host, MotionValidity::Cause::Seek, nullptr));
			Assert::IsTrue(engine.motionValidity.Epoch() != before);
			MotionValidity::Pending pending;
			Assert::IsTrue(engine.TakeInvalidation(pending));
			Assert::IsTrue(pending.cause == MotionValidity::Cause::Seek);
		}

		// P5a-rest (item l, fix C): GpuReleased of a host stops and drops that host's producer and clears the engine-ready
		// flag; another host's producer (a replacement renderer) is untouched; other lifecycle events do nothing.
		TEST_METHOD(ReleasedHostStopsOnlyItsOwnProducer)
		{
			int host = 0, replacement = 0;
			VectorEngine engine(&host);
			VectorEngine next(&replacement);
			engine.PublishProducer(std::make_shared<MotionAhead::Producer>());
			next.PublishProducer(std::make_shared<MotionAhead::Producer>());
			engine.motionProducerStartFailed = true;   // W2-C1: the release clears the latches and the back-off
			engine.motionProducerStartRetry.OnStopped(1000);
			const std::shared_ptr<MotionAhead::Producer> loopCopy = engine.LoopProducer();   // a render-loop copy in flight
			VectorEngineExtension extension;
			RendererExtension::LifecycleFacts f;
			f.host = &host;
			f.kind = RendererExtension::Lifecycle::GpuCreated;
			extension.OnLifecycle(f);
			Assert::IsTrue(engine.motionProducer != nullptr, L"only the release stops it");
			f.kind = RendererExtension::Lifecycle::GpuReleased;
			extension.OnLifecycle(f);
			Assert::IsTrue(engine.motionProducer == nullptr);
			Assert::IsFalse(engine.motionProducerStartFailed, L"start latch cleared");
			Assert::IsFalse(engine.motionProducerStartRetry.Recovering(), L"back-off cleared");
			Assert::IsTrue(engine.State().state != VectorDemand::MotionEngineState::On, L"not on without a producer");
			Assert::IsTrue(loopCopy != nullptr && !loopCopy->Running(), L"a copy in flight keeps a stopped producer");
			Assert::IsTrue(next.motionProducer != nullptr, L"the replacement is untouched");
			extension.OnLifecycle(f);   // a second release: nothing left
			Assert::IsFalse(VectorEngine::ReleaseProducerFor(&host));
			Assert::IsTrue(VectorEngine::ReleaseProducerFor(&replacement));
			Assert::IsTrue(next.motionProducer == nullptr);
		}

		// P5a-rest (audit F4): the whole route as the renderer has it - the hook layer's NotifyQueue, the hub, this
		// module registered in it, the directory, and the real sink InvalidateHost<Impl> calling the host's own
		// RequestMotionInvalidate. Reset and Gap arrive with their old causes, in order; the gap's detail is stored.
		TEST_METHOD(QueueEventsThroughTheHubReachTheHostsRequestMotionInvalidate)
		{
			struct FakeImpl
			{
				std::vector<MotionValidity::Cause> causes;
				void RequestMotionInvalidate(MotionValidity::Cause cause) { causes.push_back(cause); }
			} impl;
			struct Fwd : RendererExtension::IRendererExtension
			{
				void OnQueue(const RendererExtension::QueueFacts& f) override { Vpv::Hub::ExtensionHub::Instance().OnQueue(f); }
			};
			struct Scope
			{
				Scope() { RendererExtension::ResetForTesting(); Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
				~Scope() { RendererExtension::ResetForTesting(); Vpv::Hub::ExtensionHub::Instance().ResetModulesForTesting(); }
			} scope;
			Vpv::Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Vpv::Hub::ISkeletonModule>(new VectorEngineExtension()));
			RendererExtension::Register(std::unique_ptr<RendererExtension::IRendererExtension>(new Fwd()));
			VectorEngine engine(&impl, &InvalidateHost<FakeImpl>);
			RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, &impl);
			RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Gap, &impl, -1, 0, 0, 0, "missed frames");
			Assert::AreEqual<size_t>(2, impl.causes.size());
			Assert::IsTrue(impl.causes[0] == MotionValidity::Cause::Resync);
			Assert::IsTrue(impl.causes[1] == MotionValidity::Cause::Gap);
			Assert::AreEqual(std::string("missed frames"), std::string(engine.motionGapDetail.load()));
			RendererExtension::ResetForTesting();   // no hub registered (the dependency VectorEngineExtension.h states)
			RendererExtension::NotifyQueue(RendererExtension::QueueEvent::Reset, &impl);
			Assert::AreEqual<size_t>(2, impl.causes.size(), L"without the hub the event reaches nothing");
		}
	};

	// F2: IVectorEngine::SeedFieldOf, the camera fit's only input (the optical-flow seed, never the guided live field).
	TEST_CLASS(VectorEngineSeedFieldTests)
	{
	public:
		struct Rig
		{
			pl_tex_t live{}, seedF{}, seedB{};
			SeedView view;
			// halvings 0: a 1080p search (seed 120 x 68 = the live grid); 1: a lowRes 4K search (seed 120 x 68 under a live 240 x 135).
			explicit Rig(int halvings = 0)
			{
				live.params.w = halvings ? 240 : 120;
				live.params.h = halvings ? 135 : 68;
				seedF.params.w = seedB.params.w = 120;
				seedF.params.h = seedB.params.h = 68;
				view.field = &live;
				view.seed.fwd = &seedF;
				view.seed.bwd = &seedB;
				view.seed.gridW = 120;
				view.seed.gridH = 68;
				view.seed.halvings = halvings;
				view.seed.tolerance = 3.0f;
				view.seed.weightPenalty = 6.0f;
				view.seed.consistencyPx = 1.5f;
				view.seed.liveGridW = live.params.w;
				view.seed.liveGridH = live.params.h;
			}
		};

		TEST_METHOD(TheSeedIsAbsentWhenItDidNotFeedThePair)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t tex{};
			tex.params.w = 120;
			tex.params.h = 68;
			FakeView plain;
			plain.field = &tex;
			plain.from = 5;
			Rig rig;
			VectorEngine engine;
			SeedField seed;
			Assert::IsFalse(engine.SeedFieldOf(6, seed), L"no matcher bound");
			// A matcher view that predates the seed (the interface default): FieldOf answers, SeedFieldOf never does.
			EstimateFieldViewGuard viewGuard(engine, &plain);
			FakeMatcher matcher;
			RunOne(engine, matcher, true, true, 5, 6);
			VerifiedField field;
			Assert::IsTrue(engine.FieldOf(6, field));
			Assert::IsFalse(engine.SeedFieldOf(6, seed), L"the live field is never served as the seed");
			// Engine off / failed / matcher-only / candidate or replace mode: the matcher says the seed did not feed it.
			rig.view.from = 5;
			rig.view.seeded = false;
			engine.BindMatcher(&rig.view);
			Assert::IsTrue(engine.FieldOf(6, field));
			Assert::IsFalse(engine.SeedFieldOf(6, seed));
			Assert::IsTrue(seed.absence == SeedAbsence::NotSeeded);
			rig.view.skipped = true;   // a cut: the searches were skipped, so this pair has no seed
			Assert::IsFalse(engine.SeedFieldOf(6, seed));
			Assert::IsTrue(seed.absence == SeedAbsence::Skipped, L"the skipped pair says so");
			rig.view.skipped = false;
			rig.view.seeded = true;
			Assert::IsTrue(engine.SeedFieldOf(6, seed));
			// M2 condition 1: a seeded pair, then a pair the seed did not feed: never the old seed.
			rig.view.seeded = false;
			RunOne(engine, matcher, true, true, 6, 7);
			rig.view.from = 6;
			Assert::IsFalse(engine.SeedFieldOf(7, seed), L"the next, unseeded pair has no seed");
			Assert::IsFalse(engine.SeedFieldOf(6, seed), L"and the seeded pair is no longer live");
			rig.view.seeded = true;
			rig.view.from = 5;
			RunOne(engine, matcher, true, true, 5, 6);
			Assert::IsTrue(engine.SeedFieldOf(6, seed));
			rig.view.seed.bwd = nullptr;
			Assert::IsFalse(engine.SeedFieldOf(6, seed), L"both seed planes are needed (the consistency check)");
			engine.BindMatcher(nullptr);
		}

		// P-NVOF-SPLIT (owner decision 2026-12-05; reviewer R7 M2): the real engine's CameraSeedFieldOf answers NO seed whenever there
		// is no producer or the producer's camera fit is not consuming, even while the shared seed (SeedFieldOf) answers: the camera
		// fit never reads the shared, hinted stream (only the IVectorEngine interface default, for fakes, forwards).
		// Fails if the engine forwards to SeedFieldOf (the round-2 design): CameraSeedFieldOf(6) would answer the shared seed here.
		// Negative control (premise): SeedFieldOf answers true in each state, so the false answers are the camera rule, not an empty rig.
		TEST_METHOD(TheCameraSeedIsAbsentWithoutACameraConsumingProducer)
		{
			GlobalDecisionsResetGuard resetGuard;
			Rig rig;
			rig.view.from = 5;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &rig.view);
			struct ProducerClearGuard { VectorEngine& e; ~ProducerClearGuard() { e.PublishProducer(nullptr); } } prodClear{ engine };
			FakeMatcher matcher;
			RunOne(engine, matcher, true, true, 5, 6);
			SeedField shared, camera;
			Assert::IsTrue(engine.SeedFieldOf(6, shared), L"premise: the shared seed answers");
			Assert::IsFalse(engine.CameraSeedFieldOf(6, camera), L"no producer: no camera seed");
			Assert::IsTrue(camera.fwd == nullptr && camera.bwd == nullptr, L"and never the shared seed's textures");
			auto producer = std::make_shared<MotionAhead::Producer>();   // not started: a plan without the camera consuming
			producer->SetCameraConsumes(false);
			engine.PublishProducer(producer);
			Assert::IsTrue(engine.SeedFieldOf(6, shared), L"premise: the shared seed still answers");
			camera = SeedField();
			Assert::IsFalse(engine.CameraSeedFieldOf(6, camera), L"a producer whose camera fit is not consuming: no camera seed");
			Assert::IsTrue(camera.fwd == nullptr && camera.bwd == nullptr, L"never the shared seed's textures");
			engine.PublishProducer(nullptr);
			engine.BindMatcher(nullptr);
		}

		TEST_METHOD(TheSeedFollowsFieldOfsPairEpochAndLifetimeRules)
		{
			GlobalDecisionsResetGuard resetGuard;
			Rig rig;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &rig.view);
			struct ValidityUnbindGuard { VectorEngine& e; ~ValidityUnbindGuard() { e.motionValidity.Unbind(); } } unbindGuard{ engine };
			FakeMatcher matcher;
			SeedField seed;
			RunOne(engine, matcher, true, false, 5, 6);   // a failed estimate records nothing
			rig.view.from = 5;
			Assert::IsFalse(engine.SeedFieldOf(6, seed));
			RunOne(engine, matcher, true, true, 5, 6);
			Assert::IsTrue(engine.SeedFieldOf(6, seed));
			Assert::AreEqual<uint64_t>(6, seed.seq);
			Assert::AreEqual<uint64_t>(5, seed.pairFrom);
			Assert::AreEqual<uint64_t>(6, seed.pairTo);
			Assert::IsTrue(seed.fwd == &rig.seedF && seed.bwd == &rig.seedB, L"the seed planes, never the live field");
			Assert::IsTrue(seed.fwd != &rig.live);
			Assert::IsFalse(engine.SeedFieldOf(5, seed), L"only the live pair");
			Assert::IsFalse(engine.SeedFieldOf(0, seed));
			rig.view.from = 0;   // the live outputs are being replaced: the seed goes with them (valid until the next estimate)
			Assert::IsFalse(engine.SeedFieldOf(6, seed));
			rig.view.from = 5;
			Assert::IsTrue(engine.SeedFieldOf(6, seed));
			// The stamp: unbound the default; bound, the Indicator's stamp of the pair's later frame (as FieldOf).
			Assert::AreEqual<uint32_t>(0, seed.stamp.era);
			const std::shared_ptr<VpIndicator::Indicator> ind = std::make_shared<VpIndicator::Indicator>(VpIndicator::NextEra(), 64);
			ind->Seal(6);
			engine.motionValidity.Bind(ind);
			Assert::IsTrue(engine.SeedFieldOf(6, seed));
			VerifiedField field;
			Assert::IsTrue(engine.FieldOf(6, field));
			Assert::AreNotEqual<uint32_t>(0, seed.stamp.era);
			Assert::IsTrue(VpIndicator::SameFor(field.stamp, seed.stamp, ~VpIndicator::CounterMask(0)), L"the same stamp as FieldOf");
			engine.motionValidity.Unbind();
			// An invalidation: vectors of an older epoch are never served.
			engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			Assert::IsFalse(engine.SeedFieldOf(6, seed));
			// An invalidation during the estimate is never recorded as current.
			const uint64_t chosen = engine.motionValidity.Epoch();
			std::vector<std::string> calls;
			matcher.calls = &calls;
			engine.Estimate(6, 7, false, 24.0, chosen, true, matcher,
				[&]() { engine.motionValidity.Invalidate(MotionValidity::Cause::Gap); return true; },
				[](const FallbackCatalog::Decision& d) { g_decisions.push_back(d); });
			rig.view.from = 6;
			Assert::IsFalse(engine.SeedFieldOf(7, seed));
			engine.BindMatcher(nullptr);
		}

		TEST_METHOD(TheSeedLayoutIsCheckedAndReportedInSourcePixels)
		{
			GlobalDecisionsResetGuard resetGuard;
			FakeMatcher matcher;
			SeedField seed;
			{
				// 1080p: 8x8 blocks of the half size = 16 source px per texel, vectors x 2; the seed grid is the live grid.
				Rig rig(0);
				rig.view.from = 5;
				VectorEngine engine;
				EstimateFieldViewGuard viewGuard(engine, &rig.view);
				RunOne(engine, matcher, true, true, 5, 6);
				Assert::IsTrue(engine.SeedFieldOf(6, seed));
				Assert::AreEqual(120, seed.gridW);
				Assert::AreEqual(68, seed.gridH);
				Assert::AreEqual(16, seed.blockSize);
				Assert::AreEqual(2.0f, seed.scaleToSourcePx);
				Assert::AreEqual(120, seed.sourceGridW);
				Assert::AreEqual(68, seed.sourceGridH);
				Assert::AreEqual(3.0f, seed.sadTrustMax);
				Assert::AreEqual(6.0f, seed.weightPenalty);
				Assert::AreEqual(1.5f, seed.consistencyPx);
				rig.view.seed.gridW = 119;   // a seed that does not cover the live grid: refused, never guessed
				rig.seedF.params.w = rig.seedB.params.w = 119;
				Assert::IsFalse(engine.SeedFieldOf(6, seed));
				engine.BindMatcher(nullptr);
			}
			{
				// lowRes 4K: the inner searched a half-size copy: 32 source px per texel, vectors x 4, onto the live 240 x 135.
				Rig rig(1);
				rig.view.from = 5;
				VectorEngine engine;
				EstimateFieldViewGuard viewGuard(engine, &rig.view);
				RunOne(engine, matcher, true, true, 5, 6);
				Assert::IsTrue(engine.SeedFieldOf(6, seed));
				Assert::AreEqual(32, seed.blockSize);
				Assert::AreEqual(4.0f, seed.scaleToSourcePx);
				Assert::AreEqual(240, seed.sourceGridW);
				Assert::AreEqual(135, seed.sourceGridH);
				rig.seedB.params.h = 67;   // the two planes differ: refused
				Assert::IsFalse(engine.SeedFieldOf(6, seed));
				rig.seedB.params.h = 68;
				rig.view.seed.halvings = 0;   // claimed 16-px texels under a 240 x 135 live grid: the layout does not add up
				Assert::IsFalse(engine.SeedFieldOf(6, seed));
				rig.view.seed.halvings = 1;
				rig.view.seed.tolerance = 0.0f;   // no trust rule: refused
				Assert::IsFalse(engine.SeedFieldOf(6, seed));
				engine.BindMatcher(nullptr);
			}
		}

		// B4 M1 / M4 / L2: confirmed U7 cut refuses FieldOf, SeedFieldOf, and EngineGlobal through PairServes;
		// FieldOf populates VerifiedField::trust and bwd and rejects snapshot slot `to` mismatch.
		TEST_METHOD(ConfirmedCutRefusesFieldSeedAndGlobalAndTrustBwdPopulated)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t liveTex{}, trustTex{}, bwdTex{}, seedF{}, seedB{};
			liveTex.params.w = 120; liveTex.params.h = 68;
			seedF.params.w = 120; seedF.params.h = 68;
			seedB.params.w = 120; seedB.params.h = 68;
			SeedView view;
			view.field = &liveTex;
			view.trust = &trustTex;
			view.bwd = &bwdTex;
			view.from = 5;
			view.seeded = true;
			view.seed.fwd = &seedF;
			view.seed.bwd = &seedB;
			view.seed.gridW = 120; view.seed.gridH = 68;
			view.seed.liveGridW = 120; view.seed.liveGridH = 68;
			view.seed.halvings = 0;
			view.seed.tolerance = 0.25f;
			view.seed.consistencyPx = 2.0f;
			view.seed.weightPenalty = 0.1f;
			VectorEngine engine;
			FakeMatcher matcher;
			EstimateFieldViewGuard viewGuard(engine, &view);

			const float usable[4] = { 1.0f, -0.5f, 0.2f, 1.0f };
			RunOne(engine, matcher, true, true, 5, 6);
			engine.NoteEngineGlobal(5, 6, usable, 0);

			// Negative control (no cut): FieldOf (with trust + bwd), SeedFieldOf, and EngineGlobal all serve.
			VerifiedField vf;
			SeedField sf;
			GlobalVec gv;
			Assert::IsTrue(engine.FieldOf(6, vf), L"no cut: FieldOf serves");
			Assert::IsTrue(vf.fwd == &liveTex && vf.trust == &trustTex && vf.bwd == &bwdTex,
				L"B4 M4: FieldOf populates fwd, trust, and bwd from matcher view");
			Assert::IsTrue(engine.SeedFieldOf(6, sf), L"no cut: SeedFieldOf serves");
			Assert::IsTrue(engine.EngineGlobal(6, gv) && gv.valid, L"no cut: EngineGlobal serves");

			// Inject a confirmed U7 cut at seq 6: all three readers must refuse via PairServes and increment cut refusals.
			struct CutReaderGuard
			{
				MotionValidity::State::ConfirmedCutFn prev;
				CutReaderGuard(MotionValidity::State::ConfirmedCutFn fn)
					: prev(MotionValidity::State::ConfirmedCutReader().exchange(fn, std::memory_order_acq_rel)) {}
				~CutReaderGuard() { MotionValidity::State::ConfirmedCutReader().store(prev, std::memory_order_release); }
			} cutGuard([](uint64_t seq) { return seq == 6; });

			const uint64_t beforeRefusals = engine.motionValidity.ConfirmedCutRefusals();
			Assert::IsFalse(engine.FieldOf(6, vf), L"B4 M1: confirmed cut refuses FieldOf");
			Assert::IsFalse(engine.SeedFieldOf(6, sf), L"B4 M1: confirmed cut refuses SeedFieldOf");
			Assert::IsFalse(engine.EngineGlobal(6, gv), L"B4 M1: confirmed cut refuses EngineGlobal");
			Assert::IsTrue(engine.motionValidity.ConfirmedCutRefusals() >= beforeRefusals + 3,
				L"all three readers must ask PairServes and record cut refusals");
			engine.BindMatcher(nullptr);
		}

		// GAP-14 (Batch 3): a failed or stale-epoch NoteEstimated must clear snapshotOfFrom_ so a later
		// succeeding estimate does not promote stale (10, 11) into fields_[1] (with positive control).
		TEST_METHOD(FailedOrStaleEstimateClearsPendingSnapshotFromSoNextEstimateNeverPromotesStalePair)
		{
			GlobalDecisionsResetGuard resetGuard;
			pl_tex_t liveTex{}, snapTex{};
			liveTex.params.w = 16; liveTex.params.h = 16;
			snapTex.params.w = 16; snapTex.params.h = 16;
			FakeView view;
			view.field = &liveTex;
			view.snapField = &snapTex;
			VectorEngine engine;
			EstimateFieldViewGuard viewGuard(engine, &view);
			FakeMatcher matcher;
			VerifiedField vf;

			// 1. Positive control: Estimate(10, 11) -> NoteSnapshotTaken(10) -> succeeding Estimate(11, 12) promotes (10, 11).
			view.from = 10;
			RunOne(engine, matcher, true, true, 10, 11);
			engine.NoteSnapshotTaken(10);
			view.snapFrom = 10;
			view.snapTo = 11;
			view.from = 11;
			RunOne(engine, matcher, true, true, 11, 12);
			Assert::IsTrue(engine.FieldOf(11, vf), L"positive control: succeeding estimate promotes snapshotted (10, 11)");
			Assert::IsTrue(engine.FieldOf(12, vf), L"positive control: new live (11, 12) is served");

			// 2. Failed-estimate path: Estimate(20, 21) -> NoteSnapshotTaken(20) -> FAILED Estimate(21, 22) -> Estimate(22, 23).
			view.from = 20;
			RunOne(engine, matcher, true, true, 20, 21);
			engine.NoteSnapshotTaken(20);
			view.snapFrom = 20;
			view.snapTo = 21;
			RunOne(engine, matcher, true, false, 21, 22);
			view.from = 22;
			RunOne(engine, matcher, true, true, 22, 23);
			Assert::IsFalse(engine.FieldOf(21, vf), L"failed estimate must clear snapshotOfFrom_ so stale (20, 21) is never promoted");
			Assert::IsTrue(engine.FieldOf(23, vf), L"subsequent valid estimate (22, 23) is served as live");

			// 3. Stale-epoch path: Estimate(30, 31) -> NoteSnapshotTaken(30) -> stale-epoch Estimate(31, 32) -> Estimate(32, 33).
			view.from = 30;
			RunOne(engine, matcher, true, true, 30, 31);
			engine.NoteSnapshotTaken(30);
			view.snapFrom = 30;
			view.snapTo = 31;
			const uint64_t staleEpoch = engine.motionValidity.Epoch();
			engine.motionValidity.Invalidate(MotionValidity::Cause::Gap);
			std::vector<std::string> calls;
			matcher.calls = &calls;
			engine.Estimate(31, 32, false, 24.0, staleEpoch, true, matcher,
				[&]() { calls.push_back("estimate"); return true; },
				[](const FallbackCatalog::Decision& d) { g_decisions.push_back(d); });
			view.from = 32;
			RunOne(engine, matcher, true, true, 32, 33);
			Assert::IsFalse(engine.FieldOf(31, vf), L"stale-epoch estimate must clear snapshotOfFrom_ so (30, 31) is never promoted");
			Assert::IsTrue(engine.FieldOf(33, vf), L"fresh-epoch estimate (32, 33) is served as live");
		}
	};
}
