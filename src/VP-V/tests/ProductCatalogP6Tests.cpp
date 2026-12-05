// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// P6-CATALOG (SCO-S-1 MEDIUM, SCO-S-2 LOW; spec D:\codex\vp-handover\p3-audit\p6-catalog-spec.md, "Red contract"). The product
// catalog (src/VP-V/core/ProductCatalog.h) must say what the code does, checked against the sources:
//   1. The chroma placeholder rows (11 "chroma from luma" = ChromaUpscale::Gpu::CflModule, 21 "chroma upscale (temporal-detail
//      read path)" = BasicChroma::Gpu) have no production caller, so they are listed in UnwiredConsumers(). Negative control:
//      the debander row (2) is wired and its module (VpDebander::Module) is referenced from the host.
//   2. Row 11 declares no P13 read and carries no P13 flag (no production caller performs it; spec amendment). Negative control: the
//      debander's P3 view flag (a real render-time view) stays ViewIsActual.
//   3. Row 3 (adaptive downscale) declares the kP10gGrainLevel it Acquires in AdaptiveDownscaleStage.cpp. Negative controls: the
//      LED look-ahead row (5) does not declare it, and the stage holds no Acquire of a product it does not read (P4).
// CPU only: catalog functions and a comment- and string-stripped scan of the source text.

#include <VP-V/core/ProductCatalog.h>

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <filesystem>
#include <regex>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ProductCatalogP6TestsNs
{
	using namespace VpSkeleton;
	using namespace VpSkeleton::Catalog;

	std::string LowerBackslash(std::string s)
	{
		std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) { return char(std::tolower(c)); });
		std::replace(s.begin(), s.end(), '/', '\\');
		return s;
	}

	bool IsIdentChar(char c)
	{
		return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
	}

	// The code of a C/C++ source with every comment and every string / character literal blanked (newlines kept), so a scan
	// sees only identifiers the compiler sees: a class named in a comment or in a catalog note string is not a caller.
	std::string CodeOnly(const std::string& s)
	{
		std::string out(s);
		size_t i = 0;
		const size_t n = s.size();
		auto blank = [&out](size_t from, size_t to) {
			for (size_t k = from; k < to; ++k)
				if (out[k] != '\n')
					out[k] = ' ';
		};
		while (i < n) {
			const char c = s[i];
			if (c == '/' && i + 1 < n && s[i + 1] == '/') {
				const size_t end = s.find('\n', i);
				const size_t stop = end == std::string::npos ? n : end;
				blank(i, stop);
				i = stop;
			} else if (c == '/' && i + 1 < n && s[i + 1] == '*') {
				const size_t end = s.find("*/", i + 2);
				const size_t stop = end == std::string::npos ? n : end + 2;
				blank(i, stop);
				i = stop;
			} else if (c == 'R' && i + 1 < n && s[i + 1] == '"' && (i == 0 || !IsIdentChar(s[i - 1]) || s[i - 1] == 'u' || s[i - 1] == 'L'
				|| s[i - 1] == '8')) {
				const size_t open = s.find('(', i + 2);
				if (open == std::string::npos) {
					blank(i, n);
					break;
				}
				const std::string close = ")" + s.substr(i + 2, open - (i + 2)) + "\"";
				const size_t end = s.find(close, open + 1);
				const size_t stop = end == std::string::npos ? n : end + close.size();
				blank(i, stop);
				i = stop;
			} else if (c == '"' || (c == '\'' && (i == 0 || !std::isalnum(static_cast<unsigned char>(s[i - 1]))))) {
				size_t k = i + 1;
				while (k < n && s[k] != c && s[k] != '\n')
					k += s[k] == '\\' ? 2 : 1;
				const size_t stop = std::min(n, k + 1);
				blank(i, stop);
				i = stop;
			} else {
				++i;
			}
		}
		return out;
	}

	// A file references a module when its comment-free code names one of the module's entry classes, or when it #includes
	// one of the module's entry headers.
	struct Probe {
		std::regex code;            // an entry class named in code
		std::regex includeTarget;   // an entry header as an #include target
		std::vector<std::string> needles;   // cheap prefilter: a file naming none of these cannot match (the scan covers all of src/)
	};

	bool References(const std::string& text, const Probe& probe)
	{
		bool candidate = false;
		for (const std::string& needle : probe.needles)
			candidate = candidate || text.find(needle) != std::string::npos;
		if (!candidate)
			return false;
		const std::regex& code = probe.code;
		const std::regex& includeTarget = probe.includeTarget;
		static const std::regex include("^\\s*#\\s*include\\s*[<\"]([^>\"]+)[>\"]");
		std::istringstream lines(text);
		std::string line;
		std::smatch m;
		while (std::getline(lines, line))
			if (std::regex_search(line, m, include) && std::regex_search(m[1].str(), includeTarget))
				return true;
		return std::regex_search(CodeOnly(text), code);
	}

	// Production sources under src/ (VP-V and the host projects) that reference the module, outside the module's own folder.
	// Not production: any */tests/* folder, *Tests.cpp / *Test.cpp files and the three test projects.
	std::vector<std::string> ProductionReferences(const std::string& moduleFolder, const Probe& probe, size_t* scanned)
	{
		namespace fs = std::filesystem;
		const std::string root = SettingsTestSupport::RepoRoot() + "src";
		const std::string rootLow = LowerBackslash(root);
		const std::string folderLow = "\\" + LowerBackslash(moduleFolder) + "\\";
		const char* const testProjects[] = { "\\videoprocessor-test\\", "\\videoprocessor-betatests\\", "\\videoprocessor-configtests\\" };
		std::vector<std::string> hits;
		*scanned = 0;
		for (const fs::directory_entry& e : fs::recursive_directory_iterator(root, fs::directory_options::skip_permission_denied)) {
			if (!e.is_regular_file())
				continue;
			const std::string ext = LowerBackslash(e.path().extension().string());
			if (ext != ".h" && ext != ".hpp" && ext != ".cpp" && ext != ".inl" && ext != ".c" && ext != ".cc")
				continue;
			const std::string path = e.path().string();
			const std::string low = LowerBackslash(path);
			const std::string rel = low.substr(rootLow.size());
			bool skip = rel.find("\\tests\\") != std::string::npos || rel.find(folderLow) != std::string::npos;
			for (const char* t : testProjects)
				skip = skip || rel.compare(0, std::strlen(t), t) == 0;
			const std::string file = LowerBackslash(e.path().filename().string());
			for (const char* suffix : { "tests.cpp", "test.cpp" })
				skip = skip || (file.size() >= std::strlen(suffix) && file.compare(file.size() - std::strlen(suffix), std::strlen(suffix), suffix) == 0);
			if (skip)
				continue;
			++*scanned;
			if (References(SettingsTestSupport::ReadFile(path), probe))
				hits.push_back(path);
		}
		return hits;
	}

	std::string Join(const std::vector<std::string>& v)
	{
		std::string s;
		for (const std::string& x : v)
			s += x + "\n";
		return s;
	}

	const ConsumerRow& Row(uint16_t index, const char* expectedName)
	{
		const uint16_t id = uint16_t(kCatalogConsumerIdBase + index);
		for (const ConsumerRow& r : ConsumerRows())
			if (r.decl.id == id) {
				Assert::AreEqual(std::string(expectedName), std::string(r.decl.name), L"the catalog row index names the expected consumer");
				return r;
			}
		Assert::Fail(L"the catalog row exists");
		return ConsumerRows().front();
	}

	bool Declares(const ConsumerRow& r, ProductId p, uint8_t* lag = nullptr)
	{
		for (size_t k = 0; k < r.decl.count; ++k)
			if (r.decl.consumes[k].product == p) {
				if (lag)
					*lag = r.decl.consumes[k].lag;
				return true;
			}
		return false;
	}

	bool StartsWith(const std::string& s, const std::string& prefix)
	{
		return s.compare(0, prefix.size(), prefix) == 0;
	}

	// The chroma_upscale entry classes and headers (spec: CflModule, BasicChroma::Gpu).
	const Probe& ChromaEntry()
	{
		static const Probe p = { std::regex("\\bCflModule\\b|\\bBasicChroma\\s*::\\s*Gpu\\b"),
		                         std::regex("(^|[\\\\/])(ChromaCflGpu|BasicChromaGpu|BasicChroma)\\.h$"),
		                         { "CflModule", "BasicChroma", "ChromaCflGpu" } };
		return p;
	}
	// The debander's entry class and header (negative control).
	const Probe& DebanderEntry()
	{
		static const Probe p = { std::regex("\\bVpDebander\\s*::\\s*Module\\b"), std::regex("(^|[\\\\/])VpDebander\\.h$"), { "VpDebander" } };
		return p;
	}

	TEST_CLASS(ProductCatalogP6Tests)
	{
	public:
		TEST_METHOD(ChromaPlaceholderRowsHaveNoProductionCallerAndAreUnwired)
		{
			// The scanner can fail: code and includes trip it, comments and string literals do not.
			Assert::IsTrue(References("ChromaUpscale::Gpu::CflModule cfl;\n", ChromaEntry()), L"a CflModule object trips");
			Assert::IsTrue(References("BasicChroma::Gpu::Module m;\n", ChromaEntry()), L"a BasicChroma::Gpu object trips");
			Assert::IsTrue(References("#include <VP-V/modules/scaling/chroma_upscale/ChromaCflGpu.h>\n", ChromaEntry()),
				L"including the CfL GPU header trips");
			Assert::IsTrue(References("  #include \"basic/BasicChromaGpu.h\"\n", ChromaEntry()), L"a quoted include trips");
			Assert::IsFalse(References("// CflModule::Apply\n/* BasicChroma::Gpu */ int x;\n", ChromaEntry()),
				L"comments are not callers");
			Assert::IsFalse(References("const char* n = \"ChromaCflGpu.cpp CflModule::Apply\";\n", ChromaEntry()),
				L"a note string is not a caller");
			Assert::IsFalse(References("kUserBasicChroma, ChromaUpscale::ApplyCflHookOffsets(a);\n// #include \"ChromaCflGpu.h\"\n",
				ChromaEntry()), L"the VRAM user id, the hook-offset helper and a commented include are not the entry classes");

			// Rows 11 and 21 are the scaling/chroma_upscale placeholder module's rows.
			const ConsumerRow& cfl = Row(11, "chroma from luma");
			const ConsumerRow& basic = Row(21, "chroma upscale (temporal-detail read path)");
			const std::string folder = "VP-V/modules/scaling/chroma_upscale";
			Assert::IsTrue(StartsWith(cfl.module, folder), L"row 11 is the chroma_upscale module");
			Assert::IsTrue(StartsWith(basic.module, folder), L"row 21 is the chroma_upscale module");

			// Structural: no production source outside the module folder names CflModule / BasicChroma::Gpu or includes their headers.
			size_t scanned = 0;
			const std::vector<std::string> chromaCallers = ProductionReferences(folder, ChromaEntry(), &scanned);
			Assert::IsTrue(scanned > 500, L"the scan covered the production sources");
			Assert::AreEqual(std::string(), Join(chromaCallers), L"a production caller of the chroma_upscale entry classes exists: the row is wired");

			// Negative control: the debander row (2) is wired, and the same scan finds its module referenced from the host.
			const ConsumerRow& deband = Row(2, "debander (with hold)");
			const std::string debandFolder = "VP-V/modules/repair/deband";
			Assert::IsTrue(StartsWith(deband.module, debandFolder));
			size_t scannedDeband = 0;
			const std::vector<std::string> debandCallers =
				ProductionReferences(debandFolder, DebanderEntry(), &scannedDeband);
			Assert::IsFalse(debandCallers.empty(), L"negative control: the debander module has production callers");
			bool hostHelper = false;
			for (const std::string& p : debandCallers)
				hostHelper = hostHelper || LowerBackslash(p).find("\\control\\skeleton\\rendererhosthelpers.h") != std::string::npos;
			Assert::IsTrue(hostHelper, L"negative control: the host helpers (control/skeleton/RendererHostHelpers.h) hold the debander");
			Assert::IsNull(UnwiredConsumerOf(deband.decl.id), L"negative control: the wired debander row is not listed as unwired");

			// The catalog says what the scan shows: both placeholder rows are listed as declared with no renderer call site.
			for (const ConsumerRow* r : { &cfl, &basic }) {
				const UnwiredConsumer* u = UnwiredConsumerOf(r->decl.id);
				Assert::IsNotNull(u, L"a chroma_upscale placeholder row with no production caller is listed in UnwiredConsumers()");
				Assert::IsTrue(u->item != nullptr && u->item[0] != '\0', L"the unwired entry names its item");
				const std::string note(u->note);
				Assert::IsTrue(note.find("no renderer call site") != std::string::npos, L"the note says there is no renderer call site");
				Assert::IsTrue(note.find("placeholder") != std::string::npos && note.find("scaling/chroma_upscale") != std::string::npos,
					L"the note names the placeholder module scaling/chroma_upscale");
			}
		}

		TEST_METHOD(ChromaFromLumaDeclaresNoSourceRingReadAndNoFlag)
		{
			const Registry reg = SkeletonProducts();
			// Negative control: the debander's declared P3 read is a real render-time view (VpDebander::Module is wired, test above).
			const ConsumerFlag* debandView = ConsumerFlagOf(uint16_t(kCatalogConsumerIdBase + 2), kP3AnalysisField);
			Assert::IsNotNull(debandView);
			Assert::IsTrue(debandView->kind == FlagKind::ViewIsActual, L"negative control: the wired debander keeps its P3 view flag");
			Assert::IsTrue(ActualReads(Row(2, "debander (with hold)"), reg).find("(view, ") != std::string::npos,
				L"negative control: the debander's view read is printed as actual");

			// Spec amendment (integrator): no production caller runs CflModule::Apply, so row 11 declares no P13 read and carries no P13
			// flag (a NotRead flag is a declared-unread hit for tools/check_private_copies.py rule b); the read returns with a call site.
			const ConsumerRow& cfl = Row(11, "chroma from luma");
			Assert::IsFalse(Declares(cfl, kP13SourceRing), L"row 11 declares no P13 read (no production caller)");
			Assert::IsNull(ConsumerFlagOf(cfl.decl.id, kP13SourceRing), L"row 11 carries no P13 flag");
			for (const ConsumerFlag& f : ConsumerFlags())
				Assert::IsFalse(f.consumerId == cfl.decl.id, L"row 11 carries no consumer flag at all");
			Assert::IsTrue(Declares(cfl, kP10cGrainSplitChroma), L"row 11 keeps its other declared reads (the module's future contract)");
			// Every declared read of row 11 is printed as not read; none as an actual (view) read.
			const std::string actual = ActualReads(cfl, reg);
			Assert::IsTrue(StartsWith(actual, "not read: "), L"row 11 prints no actual read");
			Assert::IsTrue(actual.find("(view, ") == std::string::npos, L"row 11 prints no view read");
		}

		TEST_METHOD(AdaptiveDownscaleDeclaresTheGrainLevelItAcquires)
		{
			// Structural: the stage Acquires kP10gGrainLevel in code (host.acquire or memo->Acquire), so a declaration is backed by a read.
			const ConsumerRow& ads = Row(3, "adaptive downscale (grain map)");
			const std::string module(ads.module);
			Assert::IsTrue(StartsWith(module, "VP-V/modules/scaling/output/"), L"row 3 is the scaling/output module");
			std::string stagePath = SettingsTestSupport::RepoRoot() + "src\\" + module + "Stage.cpp";
			std::replace(stagePath.begin(), stagePath.end(), '/', '\\');
			Assert::IsTrue(std::filesystem::exists(stagePath), L"AdaptiveDownscaleStage.cpp exists beside the row's module");
			const std::string code = CodeOnly(SettingsTestSupport::ReadFile(stagePath));
			const std::regex acquireP10g("\\b[Aa]cquire\\s*\\(\\s*(VpSkeleton\\s*::\\s*)?kP10gGrainLevel\\b");
			const std::regex acquireP4("\\b[Aa]cquire\\s*\\(\\s*(VpSkeleton\\s*::\\s*)?kP4SourceStats\\b");
			Assert::IsTrue(std::regex_search(std::string("r = fm.memo->Acquire(VpSkeleton::kP10gGrainLevel, fm.seq, f);"), acquireP10g));
			Assert::IsFalse(std::regex_search(CodeOnly("// r = host.acquire(VpSkeleton::kP10gGrainLevel, s, k);\n"), acquireP10g),
				L"a commented Acquire is not a read");
			Assert::IsTrue(std::regex_search(code, acquireP10g), L"AdaptiveDownscaleStage.cpp Acquires kP10gGrainLevel");
			Assert::IsFalse(std::regex_search(code, acquireP4), L"negative control: the stage Acquires no P4 (row 3 declares none)");

			// Negative control: a row that does not read the grain level does not declare it.
			const ConsumerRow& led = Row(5, "LED look-ahead");
			Assert::IsFalse(Declares(led, kP10gGrainLevel), L"negative control: LED look-ahead does not declare kP10gGrainLevel");

			// Row 3 keeps its held reads and declares the grain level it reads this frame (lag 0, the owner fill of the frame).
			Assert::IsTrue(Declares(ads, kSourceIdentity) && Declares(ads, kSourceGeometry), L"row 3 keeps its held reads");
			uint8_t lag = 0xFF;
			Assert::IsTrue(Declares(ads, kP10gGrainLevel, &lag), L"row 3 declares the kP10gGrainLevel it Acquires");
			Assert::AreEqual(int(0), int(lag), L"the grain level is read for the same frame (lag 0)");
		}
	};
}
