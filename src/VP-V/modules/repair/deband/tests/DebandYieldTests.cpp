// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// P-REPAIR DB-1 / DB-3 / DB-4 red tests (prepair-spec.md, API CONTRACT): "VP deband replaces libplacebo's".
//   R-DB1-a  Decide truth table: each of the five conditions false -> no yield; all true -> yield; Original -> never.
//   R-DB1-b  Apply: yield nulls deband_params and keeps Bill's params bit-exact; unyield restores them bit-exact;
//            idempotent; Bill re-projection and the VP-V refresh commute (same final state in either order).
//   R-DB1-c  the host sequence (Bill's projection -> template snapshot -> yield refresh -> per-frame PlanDeband and the
//            temporal restore of CoreSegments.inl) gives deband_params == nullptr on a VP frame with deband_strength auto,
//            keeps libplacebo's deband for deband_strength default, and hands &yieldedDebandParams to temporal frames.
//            Negative control: the same harness without the producer (the c9a7edae8 host) keeps libplacebo's deband.
//            Wiring: the real host sources call the producer from both seams (template + ApplyVpvSettingsToImpl); the
//            same checker on the sources with the producer call removed must fail (the test is not vacuous: DB-9).
//   DB-3     CoreSegments.inl feeds PlanDeband / VpDeband with LastApplyFailed(), never the lifetime Failures() counter.
//   DB-4     the host's product.debander (and .extra) status takes VpDebander::Module::ProductFallbackReason().
// Production code under test does not exist at c9a7edae8: this file is RED there by construction (it does not compile).
#include "pch.h"
#include "CppUnitTest.h"

#include <VP-V/modules/repair/deband/DebandYield.h>
#include <VP-V/core/FallbackCatalog.h>

#include <libplacebo/renderer.h>

#include <algorithm>
#include <cstring>
#include <fstream>
#include <iterator>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace DebandYieldTestsNs
{
	namespace DY = Vpv::DebandYield;

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// Bill's projected deband: every field distinct from libplacebo's defaults so a copy of the defaults (or of VP-V's graded
	// grain) can never pass a bit-exact comparison by accident.
	pl_deband_params BillParams()
	{
		pl_deband_params p = pl_deband_default_params;
		p.iterations = 3;
		p.threshold = 5.25f;
		p.radius = 21.5f;
		p.grain = 6.75f;
		return p;
	}

	bool SameDeband(const pl_deband_params& a, const pl_deband_params& b)
	{
		return std::memcmp(&a, &b, sizeof(pl_deband_params)) == 0;
	}

	// Every pl_render_params field except deband_params is left alone by Apply ("never touches anything else").
	bool SameExceptDeband(pl_render_params a, pl_render_params b)
	{
		a.deband_params = nullptr;
		b.deband_params = nullptr;
		return std::memcmp(&a, &b, sizeof(pl_render_params)) == 0;
	}

	// The ImplState fields DB-1 touches, driven in the host's order:
	//   Bill's projection (renderParams.deband_params = &Bill's params, or null) ->
	//   the LvrHostThunk.inl template: Capture FIRST (also under Original), then the yield refresh (non-Original only) ->
	//   ApplyVpvSettingsToImpl: the refresh after UpdatePipelineSlots (Original too: it restores Bill's projection) ->
	//   per frame (CoreSegments.inl): PlanDeband, then libplacebo's deband back on temporal frames / after a VP failure.
	struct HostModel
	{
		pl_render_params renderParams = pl_render_default_params;
		pl_deband_params billParams = BillParams();   // Bill's own storage (his projection points at it)
		pl_deband_params debandParams{};              // ImplState::debandParams (the active copy VP-V points at)
		pl_deband_params yieldedDebandParams{};
		bool debandYieldedToVp = false;
		bool yieldedDebandOn = false;
		DY::BillDebandSnapshot billDeband{};
		std::string strength = "auto";
		bool isAuto = true;
		bool billOn = true;
		bool exclusive = true;
		std::string debandVp = "on";
		bool grainGuard = true;
		bool original = false;
		bool producerWired = true;   // false = the c9a7edae8 host: nothing produces the yield (DB-1)

		void BillReprojects()
		{
			renderParams.deband_params = billOn ? &billParams : nullptr;
			if (!producerWired)
				return;
			billDeband = DY::Capture(strength, isAuto, renderParams);
			if (!original)
				Refresh();
		}
		void Refresh()
		{
			if (!producerWired)
				return;
			const bool yield = DY::Decide(billDeband, exclusive, debandVp, grainGuard, original);
			DY::Apply(yield, billDeband, renderParams, debandParams, debandYieldedToVp, yieldedDebandOn, yieldedDebandParams);
		}
		// CoreSegments.inl:1029-1053 (the consumer, unchanged by P-REPAIR apart from DB-3's failure flag).
		const pl_deband_params* FrameDeband(bool temporal, bool vpFailedThisFrame) const
		{
			pl_render_params frameParams = renderParams;
			const FallbackCatalog::DebandPlan plan = FallbackCatalog::PlanDeband(debandYieldedToVp, true, vpFailedThisFrame, false);
			if (debandYieldedToVp && yieldedDebandOn && (temporal || !plan.libplaceboYields))
				frameParams.deband_params = &yieldedDebandParams;
			return frameParams.deband_params;
		}
	};

	// ---- source-text probes of the host wiring (the convention of EntranceHookTests / OriginalPathwaySiteGateTests) ----

	std::string RepoRoot()
	{
		std::string path = __FILE__;
		std::replace(path.begin(), path.end(), '/', '\\');
		path.resize(path.rfind("\\src\\") + 1);
		return path;
	}

	std::string ReadSource(const std::string& relative)
	{
		std::ifstream file(RepoRoot() + relative, std::ios::binary);
		return std::string((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
	}

	// Comments and the contents of string / character literals blanked (same length, newlines kept), so brace matching and
	// call searches see code only.
	std::string CodeOnly(const std::string& s)
	{
		std::string o = s;
		const size_t n = s.size();
		size_t i = 0;
		while (i < n)
		{
			if (s[i] == '/' && i + 1 < n && s[i + 1] == '/')
			{
				while (i < n && s[i] != '\n')
					o[i++] = ' ';
			}
			else if (s[i] == '/' && i + 1 < n && s[i + 1] == '*')
			{
				const size_t end = s.find("*/", i + 2);
				const size_t stop = end == std::string::npos ? n : end + 2;
				for (; i < stop; ++i)
					if (s[i] != '\n') o[i] = ' ';
			}
			else if (s[i] == '"' || s[i] == '\'')
			{
				const char q = s[i++];
				while (i < n && s[i] != q && s[i] != '\n')
				{
					if (s[i] == '\\' && i + 1 < n)
						o[i++] = ' ';
					o[i++] = ' ';
				}
				++i;
			}
			else
				++i;
		}
		return o;
	}

	bool IsIdent(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_'; }

	// The matching close of the bracket at `open` ('(' or '{'); npos when unbalanced.
	size_t MatchClose(const std::string& code, size_t open)
	{
		const char o = code[open];
		const char c = o == '(' ? ')' : '}';
		int depth = 0;
		for (size_t k = open; k < code.size(); ++k)
		{
			if (code[k] == o)
				++depth;
			else if (code[k] == c && --depth == 0)
				return k;
		}
		return std::string::npos;
	}

	// Positions of calls `name(` (name may be qualified; not preceded by an identifier character).
	std::vector<size_t> CallsOf(const std::string& code, const std::string& name)
	{
		std::vector<size_t> at;
		size_t p = code.find(name);
		while (p != std::string::npos)
		{
			const bool boundary = p == 0 || !IsIdent(code[p - 1]);
			const size_t q = code.find_first_not_of(" \t", p + name.size());
			if (boundary && q != std::string::npos && code[q] == '(')
				at.push_back(p);
			p = code.find(name, p + 1);
		}
		return at;
	}

	// The function (not a lambda, not a control block) whose body encloses `pos`: its unqualified name, "" at file scope.
	std::string EnclosingFunction(const std::string& code, size_t pos)
	{
		size_t from = pos;
		while (true)
		{
			int depth = 0;
			size_t k = from;
			bool found = false;
			while (k > 0)
			{
				--k;
				if (code[k] == '}')
					++depth;
				else if (code[k] == '{' && depth-- == 0)
				{
					found = true;
					break;
				}
			}
			if (!found)
				return std::string();
			from = k;
			size_t e = k == 0 ? std::string::npos : code.find_last_not_of(" \t\r\n", k - 1);
			if (e != std::string::npos && e >= 4 && code.compare(e - 4, 5, "const") == 0)
				e = code.find_last_not_of(" \t\r\n", e - 5);
			if (e == std::string::npos || code[e] != ')')
				continue;
			int pd = 0;
			size_t open = e;
			for (size_t j = e + 1; j-- > 0;)
			{
				if (code[j] == ')')
					++pd;
				else if (code[j] == '(' && --pd == 0)
				{
					open = j;
					break;
				}
			}
			const size_t ie = open == 0 ? std::string::npos : code.find_last_not_of(" \t\r\n", open - 1);
			if (ie == std::string::npos || !IsIdent(code[ie]))
				continue;   // a lambda's (...) after ']' or a cast
			size_t ib = ie;
			while (ib > 0 && IsIdent(code[ib - 1]))
				--ib;
			const std::string name = code.substr(ib, ie - ib + 1);
			static const std::set<std::string> kControl = { "if", "for", "while", "switch", "catch", "return", "sizeof" };
			if (kControl.count(name) != 0)
				continue;
			return name;
		}
	}

	// Every function that reaches a call of `target` through at most `depth` levels of calls, over all `codes`.
	std::set<std::string> Reachers(const std::vector<std::string>& codes, const std::string& target, int depth)
	{
		std::set<std::string> all;
		std::set<std::string> frontier = { target };
		for (int d = 0; d < depth && !frontier.empty(); ++d)
		{
			std::set<std::string> next;
			for (const std::string& code : codes)
				for (const std::string& f : frontier)
					for (size_t at : CallsOf(code, f))
					{
						const std::string name = EnclosingFunction(code, at);
						if (!name.empty() && all.count(name) == 0)
							next.insert(name);
					}
			for (const std::string& n : next)
				all.insert(n);
			frontier = next;
		}
		return all;
	}

	// The first position in code[from, to) of a call that reaches `target` (directly or through a reacher); npos = none.
	size_t FirstReachingCall(const std::string& code, size_t from, size_t to, const std::string& target,
		const std::set<std::string>& reachers)
	{
		size_t best = std::string::npos;
		std::vector<std::string> names(reachers.begin(), reachers.end());
		names.push_back(target);
		for (const std::string& n : names)
			for (size_t at : CallsOf(code, n))
				if (at >= from && at < to && at < best)
					best = at;
		return best;
	}

	struct BodySpan
	{
		size_t open = std::string::npos, close = std::string::npos;
		bool Valid() const { return open != std::string::npos && close != std::string::npos; }
	};

	// The body of the definition whose header contains `header` and whose parameter list contains `paramHint` ("" = any).
	BodySpan BodyOf(const std::string& code, const std::string& header, const std::string& paramHint)
	{
		size_t p = code.find(header);
		while (p != std::string::npos)
		{
			const size_t paren = code.find('(', p + header.size() - 1);
			const size_t pclose = paren == std::string::npos ? std::string::npos : MatchClose(code, paren);
			if (pclose != std::string::npos)
			{
				const std::string params = code.substr(paren, pclose - paren);
				const size_t next = code.find_first_not_of(" \t\r\n", pclose + 1);
				const bool definition = next != std::string::npos && code[next] == '{';
				if (definition && (paramHint.empty() || params.find(paramHint) != std::string::npos))
				{
					BodySpan b;
					b.open = next;
					b.close = MatchClose(code, next);
					return b;
				}
			}
			p = code.find(header, p + 1);
		}
		return BodySpan();
	}

	struct WiringReport
	{
		bool templateCapturesFirst = false;
		bool templateReachesProducer = false;
		bool settingsReachProducer = false;
		bool settingsOrderKept = false;
		std::string detail;
	};

	// R-DB1-c wiring: the template snapshot precedes its first return (the Original early return), the template and
	// ApplyVpvSettingsToImpl (after UpdatePipelineSlots, before the existing grain policy) reach DebandYield::Apply.
	WiringReport CheckWiring(const std::string& thunkRaw, const std::string& accessRaw, const std::vector<std::string>& extraRaw)
	{
		WiringReport r;
		const std::string kProducer = "DebandYield::Apply";
		const std::string thunk = CodeOnly(thunkRaw);
		const std::string access = CodeOnly(accessRaw);
		std::vector<std::string> codes = { thunk, access };
		for (const std::string& e : extraRaw)
			codes.push_back(CodeOnly(e));
		const std::set<std::string> reachers = Reachers(codes, kProducer, 4);

		const BodySpan t = BodyOf(thunk, "VpvHostAccess::ApplyRenderParameters(", "HostImpl&");
		if (!t.Valid())
			r.detail += "template ApplyRenderParameters(HostImpl&, const SettingsT&) not found; ";
		else
		{
			const std::string body = thunk.substr(t.open, t.close - t.open);
			const size_t ret = body.find("return");
			const size_t cap = body.find(".debandStrength");
			r.templateCapturesFirst = cap != std::string::npos && (ret == std::string::npos || cap < ret);
			r.templateReachesProducer = FirstReachingCall(body, 0, body.size(), kProducer, reachers) != std::string::npos;
		}
		const BodySpan s = BodyOf(access, "ApplyVpvSettingsToImpl(", "ImplState&");
		if (!s.Valid())
			r.detail += "ApplyVpvSettingsToImpl body not found; ";
		else
		{
			const std::string body = access.substr(s.open, s.close - s.open);
			const size_t slots = body.find("UpdatePipelineSlots(");
			const size_t from = slots == std::string::npos ? 0 : slots;
			const size_t call = FirstReachingCall(body, from, body.size(), kProducer, reachers);
			r.settingsReachProducer = slots != std::string::npos && call != std::string::npos;
			const size_t policy = body.find("yieldedDebandParams.grain");
			r.settingsOrderKept = r.settingsReachProducer && (policy == std::string::npos || call < policy);
		}
		r.detail += "reachers:";
		for (const std::string& n : reachers)
			r.detail += " " + n;
		return r;
	}

	std::string Without(std::string text, const std::string& what, const std::string& with)
	{
		size_t p = text.find(what);
		while (p != std::string::npos)
		{
			text.replace(p, what.size(), with);
			p = text.find(what, p + with.size());
		}
		return text;
	}

	// The argument list (between the parentheses) of every call of `name` in `code`.
	std::vector<std::string> ArgsOfCalls(const std::string& code, const std::string& name)
	{
		std::vector<std::string> out;
		for (size_t at : CallsOf(code, name))
		{
			const size_t open = code.find('(', at + name.size());
			const size_t close = MatchClose(code, open);
			if (close != std::string::npos)
				out.push_back(code.substr(open, close - open + 1));
		}
		return out;
	}

	// DB-3: every PlanDeband / VpDeband call reads LastApplyFailed() and none reads the lifetime counter.
	bool HostUsesLastApplyFailed(const std::string& raw, std::string& why)
	{
		const std::string code = CodeOnly(raw);
		int calls = 0;
		for (const char* fn : { "FallbackCatalog::PlanDeband", "FallbackCatalog::VpDeband" })
			for (const std::string& args : ArgsOfCalls(code, fn))
			{
				++calls;
				if (args.find("LastApplyFailed()") == std::string::npos)
					why += std::string(fn) + " does not read LastApplyFailed(); ";
				if (args.find("Failures()") != std::string::npos)
					why += std::string(fn) + " still reads the lifetime Failures(); ";
			}
		if (calls < 2)
			why += "PlanDeband / VpDeband calls not found; ";
		return why.empty();
	}

	// DB-4: some ProductFallback call takes ProductFallbackReason() (directly or through the statement before it), none is
	// composed from the debander's single getters, and the extra has its own id (DB-2).
	bool HostStatusUsesProductReason(const std::string& raw, std::string& why)
	{
		const std::string code = CodeOnly(raw);
		const size_t kWindow = 1200;   // the call and the ~15 lines before it (the statement that names the reason)
		bool any = false;
		for (size_t at : CallsOf(code, "ProductFallback"))
		{
			const size_t from = at > kWindow ? at - kWindow : 0;
			const size_t open = code.find('(', at);
			const size_t close = MatchClose(code, open);
			const std::string window = code.substr(from, (close == std::string::npos ? at : close) - from);
			const bool composed = window.find("debander.LastGrainGuardFallback()") != std::string::npos
				|| window.find("debander.LastBandMemoFallback()") != std::string::npos
				|| window.find("debander.LastJndFallback()") != std::string::npos
				|| window.find("debander.LastEdgeMapFallback()") != std::string::npos;
			if (composed)
				why += "a ProductFallback reason is composed from the debander's single getters; ";
			any = any || window.find("ProductFallbackReason()") != std::string::npos;
		}
		if (!any)
			why += "no ProductFallback call takes ProductFallbackReason(); ";
		if (raw.find("\"product.debander.extra\"") == std::string::npos)
			why += "no \"product.debander.extra\" status id; ";
		return why.empty();
	}

	// The c9a7edae8 sources the negative controls run the checkers on (verbatim excerpts).
	const char* kC9a7CoreSegments = R"(
    const FallbackCatalog::DebandPlan debandPlan = FallbackCatalog::PlanDeband(
        h.debandYieldedToVp,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband),
        h.debander.Failures() > 0,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
        h.debander.LastFailureError());
    h.SyncFallback(debandPlan.fallback);
    h.SyncFallback(FallbackCatalog::VpDeband(
        h.vpvSettings.debandVp != "off",
        h.debandYieldedToVp,
        h.pipelineSlots.Runs(PipelineSlots::Id::RepairDeband),
        h.debander.Failures() > 0,
        renderImage.repr.sys == PL_COLOR_SYSTEM_DOLBYVISION,
        h.debander.LastFailureError()));
)";

	const char* kC9a7EntranceStatus = R"(
		auto syncDebandProductFallback = [&]()
		{
			const std::string& gWhy = debander.LastGrainGuardFallback();
			const std::string& bWhy = debander.LastBandMemoFallback();
			const std::string& pWhy = !gWhy.empty() ? gWhy : bWhy;
			if (!pWhy.empty())
			{
				const FallbackCatalog::Decision pd = FallbackCatalog::ProductFallback("product.debander", pWhy);
				host.EngageFallback(pd.id, pd.reason);
			}
			else
				host.ReleaseFallback("product.debander");
		};
)";
}

namespace DebandYieldTestsNs
{
	TEST_CLASS(DebandYieldTests)
	{
	public:
		TEST_METHOD(CaptureCopiesBillsProjectionAndEligibilityIsAutoStrengthWithAutoDeband)
		{
			const pl_deband_params bill = BillParams();
			pl_render_params rp = pl_render_default_params;
			rp.deband_params = &bill;
			const DY::BillDebandSnapshot on = DY::Capture("auto", true, rp);
			Assert::IsTrue(on.eligible, L"deband_strength auto with Bill's AUTO deband is eligible");
			Assert::IsTrue(on.on, L"a projected deband_params is 'on'");
			Assert::IsTrue(SameDeband(on.params, bill), L"the snapshot holds Bill's params bit-exact (a copy, not the pointer)");
			struct Case
			{
				const char* strength;
				bool isAuto;
			};
			for (const Case c : { Case{ "auto", false }, Case{ "default", true }, Case{ "light", true }, Case{ "off", true },
				Case{ "default", false } })
			{
				const DY::BillDebandSnapshot s = DY::Capture(c.strength, c.isAuto, rp);
				Assert::IsFalse(s.eligible, Wide(std::string("not eligible: ") + c.strength).c_str());
				Assert::IsTrue(s.on && SameDeband(s.params, bill), L"on / params follow the projection whatever the eligibility");
			}
			rp.deband_params = nullptr;
			const DY::BillDebandSnapshot off = DY::Capture("auto", true, rp);
			Assert::IsTrue(off.eligible, L"eligibility does not depend on the projection");
			Assert::IsFalse(off.on, L"no projected deband: off");
		}

		TEST_METHOD(DecideYieldsOnlyWhenAllFiveConditionsHoldAndNeverInOriginal)
		{
			// R-DB1-a. The five conditions: deband_vp_exclusive, deband_vp != off, deband_vp_grain_guard, Bill eligible
			// (strength auto + AUTO), not the Original pathway. Every combination over deband_vp in { off, auto, on }.
			int yields = 0, total = 0;
			for (int mask = 0; mask < 8; ++mask)
				for (const char* vp : { "off", "auto", "on" })
					for (bool original : { false, true })
					{
						DY::BillDebandSnapshot bill;
						bill.eligible = (mask & 1) != 0;
						bill.on = true;
						bill.params = BillParams();
						const bool exclusive = (mask & 2) != 0;
						const bool guard = (mask & 4) != 0;
						const bool vpOn = std::string(vp) != "off";
						const bool expected = !original && exclusive && vpOn && guard && bill.eligible;
						const bool got = DY::Decide(bill, exclusive, vp, guard, original);
						const std::string what = std::string("eligible=") + (bill.eligible ? "1" : "0") + " exclusive=" + (exclusive ? "1" : "0")
							+ " deband_vp=" + vp + " guard=" + (guard ? "1" : "0") + " original=" + (original ? "1" : "0");
						Assert::AreEqual(expected, got, Wide(what).c_str());
						yields += got ? 1 : 0;
						++total;
					}
			// Non-vacuity: both outcomes occur, and only the all-true rows yield (mask 7, deband_vp auto and on, not Original).
			Assert::AreEqual(2, yields, L"exactly two yield rows");
			Assert::AreEqual(8 * 3 * 2, total);
			// Bill's projection 'on' is not a condition: an eligible snapshot with no projected deband still yields (there is
			// nothing to keep), and the yield records yieldedOn = false.
			DY::BillDebandSnapshot offBill;
			offBill.eligible = true;
			offBill.on = false;
			Assert::IsTrue(DY::Decide(offBill, true, "on", true, false), L"eligible + switches on: yield, whatever Bill's on");
		}

		TEST_METHOD(ApplyYieldAndUnyieldAreBitExactAndIdempotent)
		{
			// R-DB1-b.
			DY::BillDebandSnapshot bill;
			bill.eligible = true;
			bill.on = true;
			bill.params = BillParams();
			pl_render_params rp = pl_render_default_params;
			const pl_render_params before = rp;
			pl_deband_params active{};
			pl_deband_params yieldedParams{};
			bool yieldedToVp = false;
			bool yieldedOn = false;

			DY::Apply(true, bill, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsNull(rp.deband_params, L"yield: libplacebo's deband off");
			Assert::IsTrue(yieldedToVp && yieldedOn, L"yield: debandYieldedToVp and yieldedDebandOn set");
			Assert::IsTrue(SameDeband(yieldedParams, bill.params), L"yield: Bill's params kept bit-exact for temporal frames");
			Assert::IsTrue(SameExceptDeband(rp, before), L"yield touches nothing but deband_params");
			const pl_deband_params yieldedOnce = yieldedParams;
			DY::Apply(true, bill, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsNull(rp.deband_params, L"yield is idempotent");
			Assert::IsTrue(yieldedToVp && yieldedOn && SameDeband(yieldedParams, yieldedOnce), L"yield is idempotent (state)");

			// VP-V's grain grading may have edited the active copy meanwhile: unyield restores Bill's params, not the edit.
			active.grain = 0.0f;
			DY::Apply(false, bill, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsTrue(rp.deband_params == &active, L"unyield: deband_params points at the active copy");
			Assert::IsTrue(SameDeband(*rp.deband_params, bill.params), L"unyield: Bill's params restored bit-exact (memcmp)");
			Assert::IsFalse(yieldedToVp || yieldedOn, L"unyield clears both flags");
			Assert::IsTrue(SameExceptDeband(rp, before), L"unyield touches nothing but deband_params");
			const pl_deband_params activeOnce = active;
			DY::Apply(false, bill, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsTrue(rp.deband_params == &active && SameDeband(active, activeOnce), L"unyield is idempotent");

			// Bill projected no deband: unyield leaves it off; yield records yieldedOn = false (nothing to restore later).
			DY::BillDebandSnapshot billOff;
			billOff.eligible = true;
			DY::Apply(false, billOff, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsNull(rp.deband_params, L"no projected deband: unyield keeps it off");
			DY::Apply(true, billOff, rp, active, yieldedToVp, yieldedOn, yieldedParams);
			Assert::IsTrue(yieldedToVp && !yieldedOn, L"yield of an off projection: yieldedOn false");

			// Negative control: a comparison that would accept libplacebo's defaults is not what passed above.
			Assert::IsFalse(SameDeband(pl_deband_default_params, bill.params), L"Bill's params differ from the defaults");
		}

		TEST_METHOD(BillReprojectionAndTheVpvRefreshCommute)
		{
			// R-DB1-b order independence: (Bill re-projection, then the VP-V refresh) and (the VP-V refresh, then Bill
			// re-projection) reach the same final state, for every switch change across both outcomes.
			struct Switches
			{
				std::string vp;
				bool exclusive;
				bool guard;
				bool original;
			};
			const Switches kCases[] = { { "on", true, true, false }, { "off", true, true, false }, { "on", false, true, false },
				{ "auto", true, false, false }, { "on", true, true, true } };
			for (const Switches& from : kCases)
				for (const Switches& to : kCases)
				{
					HostModel a;
					HostModel b;
					for (HostModel* m : { &a, &b })
					{
						m->debandVp = from.vp;
						m->exclusive = from.exclusive;
						m->grainGuard = from.guard;
						m->original = from.original;
						m->BillReprojects();
					}
					auto setTo = [&](HostModel& m) {
						m.debandVp = to.vp;
						m.exclusive = to.exclusive;
						m.grainGuard = to.guard;
						m.original = to.original;
					};
					setTo(a);
					a.BillReprojects();
					a.Refresh();
					setTo(b);
					b.Refresh();
					b.BillReprojects();
					const std::string what = "from " + from.vp + (from.original ? " (Original)" : "") + " to " + to.vp
						+ (to.original ? " (Original)" : "");
					Assert::AreEqual(a.debandYieldedToVp, b.debandYieldedToVp, Wide(what + ": debandYieldedToVp").c_str());
					Assert::AreEqual(a.yieldedDebandOn, b.yieldedDebandOn, Wide(what + ": yieldedDebandOn").c_str());
					Assert::AreEqual(a.renderParams.deband_params == nullptr, b.renderParams.deband_params == nullptr,
						Wide(what + ": deband on/off").c_str());
					if (a.renderParams.deband_params && b.renderParams.deband_params)
						Assert::IsTrue(SameDeband(*a.renderParams.deband_params, *b.renderParams.deband_params),
							Wide(what + ": the same params").c_str());
					if (a.debandYieldedToVp)
						Assert::IsTrue(SameDeband(a.yieldedDebandParams, b.yieldedDebandParams), Wide(what + ": yielded params").c_str());
				}
		}

		TEST_METHOD(HostSequenceYieldsOnVpFramesAndRestoresLibplaceboOnTemporalAndFailedFrames)
		{
			// R-DB1-c (host order; the per-frame consumer is CoreSegments.inl's, see HostModel::FrameDeband).
			HostModel host;
			host.BillReprojects();
			host.Refresh();   // ApplyVpvSettingsToImpl after the projection (a settings apply): idempotent
			Assert::IsNull(host.FrameDeband(false, false), L"deband_vp on + strength auto: no libplacebo deband on a VP frame");
			const pl_deband_params* temporal = host.FrameDeband(true, false);
			Assert::IsTrue(temporal == &host.yieldedDebandParams, L"temporal frame: &yieldedDebandParams");
			Assert::IsTrue(SameDeband(*temporal, BillParams()), L"temporal frame: Bill's projected params");
			Assert::IsTrue(host.FrameDeband(false, true) == &host.yieldedDebandParams,
				L"a VP debander failure on this frame: libplacebo's deband for this frame only");
			Assert::IsNull(host.FrameDeband(false, false), L"the next good frame yields again (DB-3)");

			HostModel kept;
			kept.strength = "default";
			kept.isAuto = false;
			kept.BillReprojects();
			const pl_deband_params* keptParams = kept.FrameDeband(false, false);
			Assert::IsNotNull(keptParams, L"deband_strength default: libplacebo's deband kept");
			Assert::IsTrue(SameDeband(*keptParams, BillParams()), L"deband_strength default: Bill's params unchanged");

			// A live switch to Original restores Bill's projection exactly (the snapshot), never VP-V's graded grain.
			host.debandParams.grain = 0.0f;
			host.original = true;
			host.Refresh();
			Assert::IsNotNull(host.renderParams.deband_params, L"Original: libplacebo's deband back");
			Assert::IsTrue(SameDeband(*host.renderParams.deband_params, BillParams()), L"Original: Bill's projection bit-exact");
			Assert::IsFalse(host.debandYieldedToVp, L"Original: no yield");

			// Negative control (DB-9): the same harness with the producer removed (c9a7edae8) keeps libplacebo's deband on a
			// VP frame, so the first assertion above cannot pass without the producer.
			HostModel c9a7;
			c9a7.producerWired = false;
			c9a7.BillReprojects();
			Assert::IsNotNull(c9a7.FrameDeband(false, false), L"control: without the producer libplacebo's deband stays on");
			Assert::IsFalse(c9a7.debandYieldedToVp, L"control: nothing sets debandYieldedToVp");
		}

		TEST_METHOD(HostCallsTheYieldProducerFromTheTemplateAndTheSettingsSeam)
		{
			// R-DB1-c wiring on the real host sources; the negative control is the same checker with the producer call removed.
			const std::string thunk = ReadSource("src\\VP-V\\host\\LvrHostThunk.inl");
			const std::string access = ReadSource("src\\VP-V\\host\\LvrHostAccess.inl");
			const std::vector<std::string> extra = { ReadSource("src\\VP-V\\host\\VpvHostImpl.cpp"),
				ReadSource("src\\VP-V\\host\\VpvHostState.h"), ReadSource("src\\VP-V\\segments\\CoreSegments.inl") };
			Assert::IsFalse(thunk.empty() || access.empty(), L"host sources found");
			const WiringReport r = CheckWiring(thunk, access, extra);
			Logger::WriteMessage(r.detail.c_str());
			Assert::IsTrue(r.templateCapturesFirst, Wide("template: the snapshot (settings.debandStrength) precedes the Original return; "
				+ r.detail).c_str());
			Assert::IsTrue(r.templateReachesProducer, Wide("template: reaches DebandYield::Apply; " + r.detail).c_str());
			Assert::IsTrue(r.settingsReachProducer, Wide("ApplyVpvSettingsToImpl: reaches DebandYield::Apply after UpdatePipelineSlots; "
				+ r.detail).c_str());
			Assert::IsTrue(r.settingsOrderKept, Wide("ApplyVpvSettingsToImpl: the yield refresh precedes the grain policy; "
				+ r.detail).c_str());

			std::vector<std::string> extraRemoved;
			for (const std::string& e : extra)
				extraRemoved.push_back(Without(e, "DebandYield::Apply(", "DebandYield::ApplyRemoved("));
			const WiringReport removed = CheckWiring(Without(thunk, "DebandYield::Apply(", "DebandYield::ApplyRemoved("),
				Without(access, "DebandYield::Apply(", "DebandYield::ApplyRemoved("), extraRemoved);
			Assert::IsFalse(removed.templateReachesProducer || removed.settingsReachProducer,
				Wide("negative control: with the producer call removed the wiring check must fail; " + removed.detail).c_str());
		}

		TEST_METHOD(HostFeedsPlanDebandWithLastApplyFailedNotTheLifetimeCounter)
		{
			// DB-3 at the host; negative control: the c9a7edae8 call sites fail the same checker.
			const std::string core = ReadSource("src\\VP-V\\segments\\CoreSegments.inl");
			Assert::IsFalse(core.empty(), L"CoreSegments.inl found");
			std::string why;
			Assert::IsTrue(HostUsesLastApplyFailed(core, why), Wide(why).c_str());
			std::string controlWhy;
			Assert::IsFalse(HostUsesLastApplyFailed(kC9a7CoreSegments, controlWhy), L"negative control: c9a7edae8 call sites fail");
			Assert::IsTrue(controlWhy.find("lifetime") != std::string::npos, Wide(controlWhy).c_str());
		}

		TEST_METHOD(HostDebanderStatusTakesProductFallbackReason)
		{
			// DB-4 (+ DB-2's own id for the extra); negative control: the c9a7edae8 status lambda fails the same checker.
			const std::string entrance = ReadSource("src\\VP-V\\segments\\EntranceSegment.cpp");
			Assert::IsFalse(entrance.empty(), L"EntranceSegment.cpp found");
			std::string why;
			Assert::IsTrue(HostStatusUsesProductReason(entrance, why), Wide(why).c_str());
			std::string controlWhy;
			Assert::IsFalse(HostStatusUsesProductReason(kC9a7EntranceStatus, controlWhy), L"negative control: c9a7edae8 status fails");
			Assert::IsTrue(controlWhy.find("single getters") != std::string::npos, Wide(controlWhy).c_str());
		}
	};
}
