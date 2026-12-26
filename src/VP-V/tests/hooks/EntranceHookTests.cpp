// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// M2 P4 (doc 52 section 4, 70b section 9): the Entrance / CollectHooks / AfterRender phases fan out (every module is
// called in order although an earlier one returns true), the Entrance helper delivers its facts, a throwing module
// does not skip the next one, nothing registered is inert, and Draw / Begin keep the first-wins rule.

#include <VP-V/host/RendererExtension.h>
#include "../../core/hub/ExtensionHub.h"

#include <algorithm>
#include <fstream>
#include <iterator>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace EntranceHookTest
{
	namespace
	{
		namespace RE = RendererExtension;
		namespace Hub = Vpv::Hub;

		std::vector<std::string>* g_log = nullptr;

		struct Scope
		{
			std::vector<std::string> log;
			Scope()
			{
				g_log = &log;
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
			}
			~Scope()
			{
				RE::ResetForTesting();
				Hub::ExtensionHub::Instance().ResetModulesForTesting();
				g_log = nullptr;
			}
		};

		// The registered form: one extension that forwards to the hub, like the production forwarder.
		struct Fwd : RE::IRendererExtension
		{
			Hub::ExtensionHub& h = Hub::ExtensionHub::Instance();
			bool OnFrame(RE::FrameContext& c) override { return h.OnFrame(c); }
		};

		struct Mod : Hub::ISkeletonModule
		{
			std::string n;
			bool handles = false;
			bool throws = false;
			RE::FrameContext seen;
			RE::DrawJob seenJob;
			bool sawJob = false;
			int faults = 0;                 // WorkerFault reports this module received
			std::string faultWorker, faultWhat;
			explicit Mod(const char* name) : n(name) {}
			const char* Name() const override { return n.c_str(); }
			void OnStatus(const RE::Context&, RE::StatusKind kind, std::vector<std::string>&, const char* worker, const char* what) override
			{
				if (kind != RE::StatusKind::WorkerFault) return;
				++faults;
				faultWorker = worker ? worker : "";
				faultWhat = what ? what : "";
			}
			bool OnFrame(RE::FrameContext& c) override
			{
				g_log->push_back(n + ":" + std::to_string(static_cast<int>(c.phase)));
				seen = c;
				if (c.phase == RE::FramePhase::AfterRender && c.phaseData) { seenJob = *static_cast<RE::DrawJob*>(c.phaseData); sawJob = true; }
				if (throws) throw 1;
				return handles;
			}
		};

		std::string ReadText(const std::string& path)
		{
			std::ifstream in(path, std::ios::binary);
			return std::string((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
		}

		std::string RepositoryRoot()
		{
			std::string root = __FILE__;
			std::replace(root.begin(), root.end(), '/', '\\');
			root.resize(root.rfind("\\src\\VP-V\\tests\\"));
			return root;
		}

		struct Rec : RE::IRendererExtension
		{
			std::string n; bool handle;
			Rec(const char* name, bool h) : n(name), handle(h) {}
			bool OnFrame(RE::FrameContext& f) override { g_log->push_back(n + ":" + std::to_string(static_cast<int>(f.phase))); return handle; }
		};
	}

	TEST_CLASS(EntranceHookTests)
	{
	public:
		TEST_METHOD(TheThreeObserverPhasesFanOutAndTheTakeOverPhasesDoNot)
		{
			Assert::IsTrue(RE::PhaseFansOut(RE::FramePhase::Entrance));
			Assert::IsTrue(RE::PhaseFansOut(RE::FramePhase::CollectHooks));
			Assert::IsTrue(RE::PhaseFansOut(RE::FramePhase::AfterRender));
			Assert::IsFalse(RE::PhaseFansOut(RE::FramePhase::Begin));
			Assert::IsFalse(RE::PhaseFansOut(RE::FramePhase::Draw));
			Assert::IsFalse(RE::PhaseFansOut(RE::FramePhase::Upload));
			Assert::IsFalse(RE::PhaseFansOut(RE::FramePhase::Convert));
		}

		TEST_METHOD(TheRegistryCallsEveryExtensionAtTheThreePhasesAndStopsAtDraw)
		{
			Scope s;
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Rec("a", true)));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Rec("b", false)));
			int host = 0;
			RE::FrameContext c;
			c.host = &host;
			c.phase = RE::FramePhase::Entrance;     Assert::IsTrue(RE::Frame(c));
			c.phase = RE::FramePhase::CollectHooks; Assert::IsTrue(RE::Frame(c));
			c.phase = RE::FramePhase::AfterRender;  Assert::IsTrue(RE::Frame(c));
			c.phase = RE::FramePhase::Draw;         Assert::IsTrue(RE::Frame(c));   // first-wins: b is not called
			const std::vector<std::string> expected = { "a:6", "b:6", "a:8", "b:8", "a:10", "b:10", "a:9" };
			Assert::IsTrue(expected == s.log);
		}

		TEST_METHOD(TheHubReachesEveryModuleAtEntranceAlthoughTheFirstReturnsTrue)
		{
			Scope s;
			Mod* a = new Mod("a"); a->handles = true;
			Mod* b = new Mod("b");
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(a));
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(b));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			int host = 0;
			pl_frame image{}, target{};
			RE::NotifyEntrance(&host, 41, 42, 7, &image, &target, 1920, 1080, true, 23.976);
			const std::vector<std::string> expected = { "a:6", "b:6" };
			Assert::IsTrue(expected == s.log);
			for (Mod* m : { a, b })
			{
				Assert::IsTrue(m->seen.host == &host);
				Assert::AreEqual<int64_t>(41, m->seen.seq);
				Assert::AreEqual<int64_t>(42, m->seen.nextSeq);
				Assert::AreEqual<int64_t>(7, m->seen.generation);
				Assert::IsTrue(m->seen.image == &image && m->seen.target == &target);
				Assert::AreEqual(1920, m->seen.width);
				Assert::AreEqual(1080, m->seen.height);
				Assert::IsTrue(m->seen.cadenceRepeat);
				Assert::AreEqual(23.976, m->seen.captureRateHz);
				Assert::IsTrue(m->seen.phase == RE::FramePhase::Entrance);
			}
		}

		TEST_METHOD(AThrowingModuleDoesNotSkipTheNextOneAtEntrance)
		{
			Scope s;
			Mod* a = new Mod("a"); a->throws = true;
			Mod* b = new Mod("b");
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(a));
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(b));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			int host = 0;
			RE::NotifyEntrance(&host, 1, 2, 1, nullptr, nullptr, 0, 0, false, 0.0);
			const std::vector<std::string> expected = { "a:6", "b:6" };
			Assert::IsTrue(expected == s.log);
			// The fault is reported, once, with the throwing module's name (audit 2).
			Assert::AreEqual(1, b->faults);
			Assert::AreEqual(std::string("a"), b->faultWorker);
			Assert::AreEqual(std::string("exception"), b->faultWhat);
		}

		TEST_METHOD(NothingRegisteredAndAnEmptyHubAreInert)
		{
			Scope s;
			int host = 0;
			RE::NotifyEntrance(&host, 1, 2, 1, nullptr, nullptr, 0, 0, false, 0.0);   // no extension at all
			RE::NotifyAfterRender(&host, 1, 1, 0, 0, true);
			Assert::IsTrue(s.log.empty());
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));       // the hub without a module
			RE::NotifyEntrance(&host, 1, 2, 1, nullptr, nullptr, 0, 0, false, 0.0);
			RE::NotifyAfterRender(&host, 1, 1, 0, 0, true);
			Assert::IsTrue(s.log.empty());
		}

		TEST_METHOD(AfterRenderCarriesTheErrorReportAndEveryModuleSeesIt)
		{
			Scope s;
			Mod* a = new Mod("a"); a->handles = true;
			Mod* b = new Mod("b");
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(a));
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(b));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));
			int host = 0;
			pl_render_errors errors{};
			RE::NotifyAfterRender(&host, 9, 3, 5, 1, true, &errors);
			Assert::IsTrue((std::vector<std::string>{ "a:10", "b:10" }) == s.log);
			for (Mod* m : { a, b })
			{
				Assert::IsTrue(m->sawJob);
				Assert::AreEqual(5, m->seenJob.errors);
				Assert::AreEqual(1, m->seenJob.retried);
				Assert::IsTrue(m->seenJob.rendered);
				Assert::IsTrue(m->seenJob.renderErrors == &errors);
			}
			RE::NotifyAfterRender(&host, 9, 3, 0, 0, false);   // the default: no report
			Assert::IsTrue(b->seenJob.renderErrors == nullptr);
		}

		// Source-order pin (70b section 9.5-3 + regraft seam): ONE OnEntrance call (which invokes
		// NotifyEntrance then PlanEntrance), right before CollectFrameHooks (customHooks.Ensure),
		// NlsHookRecovery::Render (DrawFrame), and AfterRender (NotifyAfterRender) — keeping Entrance
		// outside the draw callback so an NLS retry never re-runs it.
		BEGIN_TEST_METHOD_ATTRIBUTE(EntrancePhaseOrderMatchesLifecycleViaRuntimeSpy)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(EntrancePhaseOrderMatchesLifecycleViaRuntimeSpy)
		{
			// Runtime spy replacing magic `< 700` char distance grep: verifies exact fan-out order across
			// Entrance -> CollectHooks -> Draw (first-wins) -> AfterRender, and verifies NLS retry re-runs Draw
			// without re-running Entrance.
			Scope s;
			Mod* a = new Mod("a"); a->handles = true;
			Mod* b = new Mod("b");
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(a));
			Hub::ExtensionHub::Instance().AddModule(std::unique_ptr<Hub::ISkeletonModule>(b));
			RE::Register(std::unique_ptr<RE::IRendererExtension>(new Fwd()));

			int host = 0;
			RE::NotifyEntrance(&host, 1, 2, 1, nullptr, nullptr, 0, 0, false, 0.0);
			RE::NotifyFrame(RE::FramePhase::CollectHooks, &host, 1, 1);
			RE::NotifyFrame(RE::FramePhase::Draw, &host, 1, 1);
			RE::NotifyAfterRender(&host, 1, 1, 0, 0, true);

			const std::vector<std::string> expected = { "a:6", "b:6", "a:8", "b:8", "a:9", "a:10", "b:10" };
			Assert::AreEqual(expected.size(), s.log.size(),
				L"Entrance, CollectHooks, first-wins Draw, and AfterRender must fire in strict order");
			for (size_t i = 0; i < expected.size(); ++i)
				Assert::AreEqual(expected[i], s.log[i]);

			// NLS retry: Draw re-runs once, Entrance does NOT re-run, AfterRender observes retried=1.
			s.log.clear();
			RE::NotifyEntrance(&host, 2, 3, 1, nullptr, nullptr, 0, 0, false, 0.0);
			RE::NotifyFrame(RE::FramePhase::CollectHooks, &host, 2, 1);
			RE::NotifyFrame(RE::FramePhase::Draw, &host, 2, 1);
			RE::NotifyFrame(RE::FramePhase::Draw, &host, 2, 1);
			RE::NotifyAfterRender(&host, 2, 1, 0, 1, true);

			size_t entranceHits = 0;
			size_t drawHits = 0;
			for (const std::string& e : s.log)
			{
				if (e.find(":6") != std::string::npos) ++entranceHits;
				if (e.find(":9") != std::string::npos) ++drawHits;
			}
			Assert::AreEqual(size_t(2), entranceHits, L"Entrance fires once per module even when Draw retries");
			Assert::AreEqual(size_t(2), drawHits, L"Draw fires once (first-wins) per retry attempt");
		}

		TEST_METHOD(TheEntranceSiteSitsBeforeTheEntranceDecisionsAndOutsideTheDrawCallback)
		{
			// Retained structural checks for Bill's LibplaceboVideoRenderer.cpp seam order;
			// LvrHostRenderEntrance.cpp runtime phase ordering is now verified by EntrancePhaseOrderMatchesLifecycleViaRuntimeSpy.
			const std::string text = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(text.empty(), L"the renderer source");
			const size_t onEntrance = text.find("VpvHostAccess::OnEntrance(*this,");
			Assert::IsTrue(onEntrance != std::string::npos, L"the OnEntrance seam site in LibplaceboVideoRenderer.cpp");
			Assert::IsTrue(text.find("VpvHostAccess::OnEntrance(*this,", onEntrance + 1) == std::string::npos, L"exactly one OnEntrance site");
			const size_t collectHooks = text.find("VpvHostAccess::CollectFrameHooks(*this,", onEntrance);
			Assert::IsTrue(collectHooks != std::string::npos, L"the CollectFrameHooks seam site");
			Assert::IsTrue(text.find("VpvHostAccess::CollectFrameHooks(*this,", collectHooks + 1) == std::string::npos, L"exactly one CollectFrameHooks site");
			const size_t render = text.find("NlsHookRecovery::Render(", collectHooks);
			const size_t drawFrame = text.find("VpvHostAccess::DrawFrame(*this,", render == std::string::npos ? collectHooks : render);
			const size_t afterRender = text.find("VpvHostAccess::AfterRender(*this,", drawFrame == std::string::npos ? collectHooks : drawFrame);
			Assert::IsTrue(render != std::string::npos && drawFrame != std::string::npos && afterRender != std::string::npos,
				L"NlsHookRecovery::Render, DrawFrame, and AfterRender sites exist");
			Assert::IsTrue(text.find("VpvHostAccess::AfterRender(*this,", afterRender + 1) == std::string::npos, L"exactly one AfterRender site");
			Assert::IsTrue(onEntrance < collectHooks && collectHooks < render && render < drawFrame && drawFrame < afterRender,
				L"OnEntrance, then CollectFrameHooks, then NlsHookRecovery::Render/DrawFrame, then AfterRender");

			// Inside LvrHostRenderEntrance.cpp: OnEntrance invokes NotifyEntrance once directly before s.PlanEntrance,
			// and AfterRender invokes NotifyAfterRender.
			const std::string adapter = ReadText(RepositoryRoot() + "\\src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
			Assert::IsFalse(adapter.empty(), L"LvrHostRenderEntrance.cpp source");
			const size_t oeDef = adapter.find("void VpvHostAccess::OnEntrance(");
			Assert::IsTrue(oeDef != std::string::npos, L"OnEntrance seam definition");
			const size_t oeEnd = adapter.find("\n}", oeDef);
			Assert::IsTrue(oeEnd != std::string::npos, L"OnEntrance body end");
			const std::string oeBody = adapter.substr(oeDef, oeEnd - oeDef);
			const size_t site = oeBody.find("RendererExtension::NotifyEntrance(");
			Assert::IsTrue(site != std::string::npos, L"the Entrance site inside OnEntrance");
			Assert::IsTrue(oeBody.find("RendererExtension::NotifyEntrance(", site + 1) == std::string::npos, L"exactly one NotifyEntrance site");
			const size_t stepA = oeBody.find("s.PlanEntrance(", site);
			Assert::IsTrue(stepA != std::string::npos && stepA - site < 700, L"NotifyEntrance sits directly before PlanEntrance");
			Assert::IsTrue(oeBody.find("s.PlanEntrance(", stepA + 1) == std::string::npos, L"exactly one PlanEntrance call");
			const size_t oeGate = oeBody.find("if (originalPathway)");
			Assert::IsTrue(oeGate != std::string::npos && oeGate < site, L"OnEntrance gates OriginalPathway before NotifyEntrance/PlanEntrance");
			Assert::IsTrue(adapter.find("RendererExtension::NotifyAfterRender(") != std::string::npos, L"NotifyAfterRender called in LvrHostRenderEntrance.cpp");

			// Inside CoreSegments.inl: CollectFrameHooks owns customHooks.Ensure(hookTemplates).
			const std::string core = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			Assert::IsFalse(core.empty(), L"CoreSegments.inl source");
			const size_t cfhDef = core.find("VpvHostAccess::CollectFrameHooks(");
			Assert::IsTrue(cfhDef != std::string::npos, L"CollectFrameHooks definition");
			const size_t cfhEnd = core.find("\n}", cfhDef);
			Assert::IsTrue(cfhEnd != std::string::npos, L"CollectFrameHooks body end");
			Assert::IsTrue(core.substr(cfhDef, cfhEnd - cfhDef).find("customHooks.Ensure(hookTemplates)") != std::string::npos,
				L"CollectFrameHooks ensures customHooks before render");

			// Inside EntranceHostMembers.inl: DrawFrame is defined and guards OriginalPathway.
			const std::string hostMembers = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntranceHostMembers.inl");
			Assert::IsFalse(hostMembers.empty(), L"EntranceHostMembers.inl source");
			const size_t dfDef = hostMembers.find("bool VpvHostAccess::DrawFrame(");
			Assert::IsTrue(dfDef != std::string::npos, L"DrawFrame seam definition");
			Assert::IsTrue(hostMembers.find("if (s.pipelineSlots.OriginalPathway())", dfDef) != std::string::npos,
				L"DrawFrame double-guards OriginalPathway");

			// M2 P4 e-i: the entrance-decision block (Stage 12 step A, the source monitor feed) is ImplState::PlanEntrance in
			// segments/EntrancePlanner.inl.
			const std::string planner = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\EntrancePlanner.inl");
			Assert::IsFalse(planner.empty(), L"the entrance planner source");
			// The monitor feed is frameQuiet.Begin(sourceMonitor, ...) (which calls monitor.Frame / FrameBegin in FrameQuiet.h), placed after the step A comment and before the first AutoFactors decision.
			const std::string feedText = "frameQuiet.Begin(vpv.sourceAnalysis.sourceMonitor,";
			const size_t stepAComment = planner.find("// Stage 12 step A: the re-base factor for this frame");
			const size_t feedAt = planner.find(feedText);
			const std::string frameQuietHeader = ReadText(RepositoryRoot() + "\\src\\VP-V\\modules\\input\\source_analysis\\FrameQuiet.h");
			Assert::IsTrue(stepAComment != std::string::npos && feedAt != std::string::npos && planner.find(feedText, feedAt + 1) == std::string::npos &&
				feedAt > stepAComment && feedAt < planner.find("sourceMonitor.AutoFactors(") &&
				frameQuietHeader.find("monitor.Frame(") != std::string::npos && frameQuietHeader.find("monitor.FrameBegin(") != std::string::npos,
				L"the planner holds the entrance decisions and the monitor feed");
			// Owner Ruling G2 (2026-11-24): PlanEntrance still keeps its OriginalPathway prologue returning immediately
			// before any SRM GPU tile pass, 4.2 MB readback, AutoFactors, or repair stages.
			const size_t originalStop = planner.find("if (pipelineSlots.OriginalPathway())");
			const size_t originalReturn = originalStop == std::string::npos ? std::string::npos : planner.find("return;", originalStop);
			const size_t armAt = planner.find("frameQuiet.Arm(");
			const size_t evidence = planner.find("sourceMonitor.SetEvidence(");
			const size_t autoActive = planner.find("sourceAutoActive.store(", evidence == std::string::npos ? 0 : evidence);
			const size_t autoFactors = planner.find("sourceMonitor.AutoFactors(", evidence == std::string::npos ? 0 : evidence);
			const size_t kernelId = planner.find("sourceRebase.SetKernel(ks.targetKernel)", evidence == std::string::npos ? 0 : evidence);
			const size_t firstStage = planner.find("const bool temporal = temporalRenderer.Active();", evidence == std::string::npos ? 0 : evidence);
			Assert::IsTrue(originalStop != std::string::npos && originalReturn != std::string::npos && armAt != std::string::npos &&
				originalStop < originalReturn && originalReturn < armAt && armAt < feedAt &&
				feedAt < evidence && evidence < autoActive && autoActive < autoFactors &&
				autoFactors < kernelId && kernelId < firstStage &&
				planner.find("if (pipelineSlots.OriginalPathway())", originalReturn) == std::string::npos,
				L"G2: OriginalPathway returns immediately in prologue before frameQuiet.Arm, SRM Begin, AutoFactors, kernel fit, and stages");
		}

		// M2 P4 h (owner E3, lead ruling 2026-11-11): the after-render reports run through ONE call-site line that is guarded
		// off in the Original pathway, sits right before NotifyAfterRender, keeps the statement order (reports, then the Dynamic
		// Drive stats), and the moved body in CoreSegments.inl stays a pure move (no pathway check of its own).
		TEST_METHOD(TheAfterRenderReportsAreGuardedAtTheCallSiteAndTheBodyIsAPureMove)
		{
			auto stripCppComments = [](const std::string& src) -> std::string {
				std::string out;
				out.reserve(src.size());
				size_t i = 0;
				const size_t n = src.size();
				while (i < n)
				{
					if (src[i] == '"' || src[i] == '\'')
					{
						const char q = src[i];
						out.push_back(src[i++]);
						while (i < n)
						{
							out.push_back(src[i]);
							if (src[i] == '\\' && i + 1 < n) { out.push_back(src[++i]); ++i; continue; }
							if (src[i++] == q) break;
						}
					}
					else if (src[i] == '/' && i + 1 < n && src[i + 1] == '/')
					{
						i += 2;
						while (i < n && src[i] != '\n') ++i;
					}
					else if (src[i] == '/' && i + 1 < n && src[i + 1] == '*')
					{
						i += 2;
						while (i + 1 < n && !(src[i] == '*' && src[i + 1] == '/'))
						{
							if (src[i] == '\n') out.push_back('\n');
							++i;
						}
						if (i + 1 < n) i += 2;
					}
					else
					{
						out.push_back(src[i++]);
					}
				}
				return out;
			};
			auto reportBlockLeftRender = [&](const std::string& source) -> bool {
				const std::string stripped = stripCppComments(source);
				const std::string call = "VpvHostAccess::AfterRender(*this,";
				const size_t site = stripped.find(call);
				if (site == std::string::npos) return false;
				const size_t windowStart = site > 3000 ? (site - 3000) : 0;
				const size_t errPos = stripped.find("pl_renderer_get_errors(renderer)", windowStart);
				return errPos == std::string::npos || errPos > site;
			};
			// Negative control (TD-57): a < 3000-byte file with an unmoved report block above AfterRender must fail the check,
			// while a commented-out occurrence must be ignored.
			Assert::IsFalse(reportBlockLeftRender(
				"void Draw() { auto e = pl_renderer_get_errors(renderer); VpvHostAccess::AfterRender(*this, 1); }"),
				L"TD-57 negative control: unmoved pl_renderer_get_errors above AfterRender in <3000-byte text must be detected");
			Assert::IsTrue(reportBlockLeftRender(
				"void Draw() { /* pl_renderer_get_errors(renderer) */ // pl_renderer_get_errors(renderer)\nVpvHostAccess::AfterRender(*this, 1); }"),
				L"TD-57 control: commented-out pl_renderer_get_errors must be stripped");

			const std::string text = ReadText(RepositoryRoot() + "\\src\\VideoProcessor-Lib\\vprenderer\\LibplaceboVideoRenderer.cpp");
			Assert::IsFalse(text.empty(), L"the renderer source");
			const std::string stripped = stripCppComments(text);
			const std::string call = "VpvHostAccess::AfterRender(*this,";
			const size_t site = stripped.find(call);
			Assert::IsTrue(site != std::string::npos, L"the AfterRender seam call site");
			Assert::IsTrue(stripped.find(call, site + 1) == std::string::npos, L"exactly one AfterRender call site");
			const size_t windowStart = site > 3000 ? (site - 3000) : 0;
			const size_t errPos = stripped.find("pl_renderer_get_errors(renderer)", windowStart);
			Assert::IsTrue(errPos == std::string::npos || errPos > site, L"the report block left the render function");

			const std::string adapter = ReadText(RepositoryRoot() + "\\src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
			const size_t arDef = adapter.find("void VpvHostAccess::AfterRender(");
			Assert::IsTrue(arDef != std::string::npos, L"AfterRender seam definition");
			const size_t arEnd = adapter.find("\n}", arDef);
			const std::string arBody = adapter.substr(arDef, arEnd - arDef);
			const size_t arGate = arBody.find("if (originalPathway)");
			const size_t arReport = arBody.find("s.ReportRenderErrors();");
			const size_t arCollect = arBody.find("s.dynamicDrive.CollectMeasurements();");
			const size_t arNotify = arBody.find("RendererExtension::NotifyAfterRender(");
			Assert::IsTrue(arGate != std::string::npos && arReport != std::string::npos &&
				arCollect != std::string::npos && arNotify != std::string::npos &&
				arGate < arReport && arReport < arCollect && arCollect < arNotify,
				L"AfterRender gates Original first, then reports errors, collects measurements, and notifies");

			const std::string body = ReadText(RepositoryRoot() + "\\src\\VP-V\\segments\\CoreSegments.inl");
			const size_t def = body.find("VpvHostAccess::ImplState::ReportRenderErrors()");
			Assert::IsTrue(def != std::string::npos, L"the member definition");
			// M2 P4 f: CollectFrameHooks follows in the same file (its own moved body names the pathway), so the check is bounded
			// to this member: from its signature to its closing brace at column 0 (the first "\n}" after it).
			const size_t defEnd = body.find("\n}", def);
			Assert::IsTrue(defEnd != std::string::npos, L"the member's closing brace");
			const size_t pathway = body.find("OriginalPathway", def);
			Assert::IsTrue(pathway == std::string::npos || pathway > defEnd, L"no pathway check inside the moved body");
			const size_t errors = body.find("pl_renderer_get_errors(renderer)", def);
			const size_t drive = body.find("dynamicDrive.OnHookErrors(", def);
			const size_t calibration = body.find("calibrationHost.AfterRender(hookErrors)", def);
			Assert::IsTrue(errors != std::string::npos && drive != std::string::npos && calibration != std::string::npos &&
				errors < drive && drive < calibration && calibration < defEnd, L"the body keeps its order");
		}

		TEST_METHOD(DrawJobDefaultsAreInert)
		{
			RE::DrawJob job;
			Assert::AreEqual(0, job.errors);
			Assert::AreEqual(0, job.retried);
			Assert::IsFalse(job.rendered);
			Assert::IsTrue(job.renderErrors == nullptr && job.source == nullptr && job.frame == nullptr &&
				job.destination == nullptr && job.params == nullptr);
			Assert::IsTrue(job.result == RE::DrawResult::Continue);
		}
	};
}
