// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
// Built without the test project's precompiled header: keep windows.h from defining min/max.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "CppUnitTest.h"

// M2 P2 (D-P2c): an interface pointer lives in the renderer DLL for the renderer's lifetime, so host code never
// caches one: Vpv::Query<T> is asked on every use (src/VP-V/abi/VpvRendererAccess.h). This static checker scans the
// host sources for the ways a result could be kept (a member or static assigned from Query, a lambda capture
// initialised from it, a member or static pointer of an IVpv* interface type) and the scanner itself is tested
// on injected text. CPU only: scans source text, no device.

#include "SettingsTestSupport.h"

#include <algorithm>
#include <cstring>
#include <regex>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace QueryNoCacheTestsNs
{
	// Host-side source folders (the plugin side, src/VP-V/abi/RendererAbiBridge.*, hands out interface objects and is
	// scanned too: its members are objects, never pointers to an interface).
	static const char* const kScanDirs[] = {
		"tools/vp-scale-render",
		"src/VP-V/abi",
		"src/VP-V/core",
		"src/VP-V/gui",
		"src/VP-V/modules",
		"src/VP-V/segments",
		"src/VideoProcessor-GUI",
		"src/VideoProcessor-Lib",
		"src/VideoProcessor-VPRendererFilter",
		"src/VideoProcessor-VPRenderer",
		"src/VideoProcessor-Config",
		"src/VideoProcessor-ConfigCore",
	};

	bool HasSourceExtension(const std::string& name)
	{
		for (const char* ext : { ".cpp", ".h", ".inl" })
		{
			const std::string e(ext);
			if (name.size() > e.size() && name.compare(name.size() - e.size(), e.size(), e) == 0) return true;
		}
		return false;
	}

	std::string Native(const std::string& relative)
	{
		std::string p = relative;
		for (char& c : p) if (c == '/') c = '\\';
		return SettingsTestSupport::RepoRoot() + p;
	}

	// F1: true when Bill's factory file cannot bypass Vpv::CreateRenderer. VP-V's `return Vpv::CreateRenderer(` is the
	// first statement of its try block and appears once; Bill's `return new LibplaceboVideoRenderer(` (kept verbatim,
	// HOOK-P3-GATES-EXPORTS) appears once, after it, with nothing between them but VP-V's own single statement (no
	// preprocessor switch, no block, no second statement), so Bill's constructor call is unreachable.
	bool FactoryCannotBypassVpv(const std::string& exports)
	{
		const char* const vpvCall = "return Vpv::CreateRenderer(";
		const char* const billCall = "return new LibplaceboVideoRenderer(";
		const size_t vpv = exports.find(vpvCall);
		const size_t bill = exports.find(billCall);
		if (vpv == std::string::npos || bill == std::string::npos || vpv > bill) return false;
		if (exports.find(vpvCall, vpv + 1) != std::string::npos || exports.find(billCall, bill + 1) != std::string::npos) return false;
		const size_t construct = exports.find("new LibplaceboVideoRenderer");
		if (construct != bill + std::strlen("return ") || exports.find("new LibplaceboVideoRenderer", construct + 1) != std::string::npos)
			return false;
		const std::string between = exports.substr(vpv, bill - vpv);
		if (between.find_first_of("#{}?") != std::string::npos) return false;
		if (std::count(between.begin(), between.end(), ';') != 1) return false;
		const size_t open = exports.rfind('{', vpv);
		if (open == std::string::npos) return false;
		if (exports.find_first_not_of(" \t\r\n", open + 1) != vpv) return false;
		const size_t beforeOpen = exports.find_last_not_of(" \t\r\n", open - 1);
		return beforeOpen != std::string::npos && beforeOpen >= 2 && exports.compare(beforeOpen - 2, 3, "try") == 0;
	}

	std::wstring Widen(const std::string& s) { return std::wstring(s.begin(), s.end()); }
	std::string Narrow(const std::wstring& s) { std::string r; for (wchar_t c : s) r.push_back(static_cast<char>(c)); return r; }

	// Repo-relative forward-slash paths of every source file below relativeDir; "tests" folders are skipped (a test
	// may hold a Query result for the length of one check).
	void Walk(const std::string& relativeDir, std::vector<std::string>& out)
	{
		WIN32_FIND_DATAW data;
		const HANDLE h = FindFirstFileW(Widen(Native(relativeDir) + "\\*").c_str(), &data);
		if (h == INVALID_HANDLE_VALUE) return;
		do
		{
			const std::string name = Narrow(data.cFileName);
			if (name == "." || name == "..") continue;
			const std::string rel = relativeDir + "/" + name;
			if (data.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY)
			{
				if (name != "tests") Walk(rel, out);
			}
			else if (HasSourceExtension(name) && rel.find("/tests/") == std::string::npos)
			{
				out.push_back(rel);
			}
		} while (FindNextFileW(h, &data));
		FindClose(h);
	}

	// The line without its // comment tail (string literals are not special-cased: no source line holds a quoted //
	// before one of the patterns below).
	std::string Code(const std::string& line)
	{
		const size_t comment = line.find("//");
		return comment == std::string::npos ? line : line.substr(0, comment);
	}

	// Pure scanner: the lines (1-based numbers, with text) that keep a Query result or an interface pointer.
	std::vector<std::string> FindCachedQueries(const std::string& text)
	{
		static const std::regex memberAssigned(R"re(\b(m_\w+|\w+_)\s*=\s*(Vpv::)?Query\s*<)re");
		static const std::regex staticQuery(R"re(\bstatic\b[^;(]*=\s*(Vpv::)?Query\s*<)re");
		static const std::regex captureQuery(R"re(\[[^\]]*=\s*(Vpv::)?Query\s*<)re");
		static const std::regex memberPointer(R"re(\bIVpv\w+\s*\*\s*(m_\w+|\w+_)\s*(=|;|\{|,|\)))re");
		static const std::regex staticPointer(R"re(\bstatic\b[^;(]*\bIVpv\w+\s*\*)re");
		std::vector<std::string> bad;
		size_t start = 0, number = 0;
		while (start <= text.size())
		{
			size_t end = text.find('\n', start);
			if (end == std::string::npos) end = text.size();
			++number;
			const std::string code = Code(text.substr(start, end - start));
			if (std::regex_search(code, memberAssigned) || std::regex_search(code, staticQuery) ||
				std::regex_search(code, captureQuery) || std::regex_search(code, memberPointer) ||
				std::regex_search(code, staticPointer))
				bad.push_back(std::to_string(number) + ": " + code);
			start = end + 1;
		}
		return bad;
	}

	TEST_CLASS(QueryNoCacheTests)
	{
	public:
		TEST_METHOD(NoHostSourceKeepsAQueryResult)
		{
			std::vector<std::string> files;
			for (const char* dir : kScanDirs) Walk(dir, files);
			Assert::IsTrue(files.size() > 100, L"the scan found too few source files: repository root is wrong");
			bool sawQuery = false;
			for (const std::string& rel : files)
			{
				const std::string text = SettingsTestSupport::ReadFile(Native(rel));
				if (text.find("Query<") != std::string::npos) sawQuery = true;
				const std::vector<std::string> bad = FindCachedQueries(text);
				if (bad.empty()) continue;
				const std::wstring message = Widen(rel) + L" line " + Widen(bad.front()) +
					L": an extension interface pointer must not be cached (D-P2c): call Vpv::Query<T> at each use";
				Assert::Fail(message.c_str());
			}
			Assert::IsTrue(sawQuery, L"no file uses Vpv::Query: the scan covers the wrong folders");
		}

		// F2 (source level; the CPU bridge test covers the behaviour): Vpv::Renderer::QueryExtension (relocated out of
		// LibplaceboVideoRenderer.cpp in Stage B Y#1) serves the bridge only, with no fallback to the extension registry,
		// whose module iids must not reach the executable.
		TEST_METHOD(RendererQueryExtensionServesOnlyTheBridge)
		{
			const std::string text = SettingsTestSupport::ReadFile(Native("src/VP-V/modules/control/renderer/VpvRenderer.cpp"));
			const size_t at = text.find("void* Renderer::QueryExtension(const char* iid)");
			Assert::IsTrue(at != std::string::npos, L"Renderer::QueryExtension definition not found in VpvRenderer.cpp");
			const size_t end = text.find("IVideoRenderer* CreateRenderer(", at);   // the next definition
			Assert::IsTrue(end != std::string::npos && end - at < 400);
			const std::string body = text.substr(at, end - at);
			Assert::IsTrue(body.find("m_attached") != std::string::npos,
				L"QueryExtension must gate on m_attached so unattached hosts cannot access VP-V extensions");
			Assert::IsTrue(body.find("m_abiBridge") != std::string::npos);
			Assert::IsTrue(body.find("RendererExtension::") == std::string::npos,
				L"QueryExtension must not fall back to RendererExtension::Query (module iids would reach the host)");
			const std::string lvr = SettingsTestSupport::ReadFile(Native("src/VideoProcessor-Lib/vprenderer/LibplaceboVideoRenderer.cpp"));
			Assert::IsTrue(lvr.find("::QueryExtension(") == std::string::npos,
				L"Bill's LibplaceboVideoRenderer.cpp must no longer carry a QueryExtension definition");
		}

		// F1 (source level): LibplaceboPluginExports.cpp delegates to Vpv::CreateRenderer (Stage B Y#1), which checks the
		// attach gate before it logs, sets config path, checks callback, or constructs Vpv::Renderer. Bill's own
		// `return new LibplaceboVideoRenderer(` stays in his file verbatim (P-BILL A1 S6, HOOK-P3-GATES-EXPORTS) but must be
		// unreachable behind VP-V's unconditional return.
		TEST_METHOD(FactoryChecksTheAttachGateBeforeBuildingARenderer)
		{
			const std::string exports = SettingsTestSupport::ReadFile(Native("src/VideoProcessor-VPRenderer/LibplaceboPluginExports.cpp"));
			Assert::IsTrue(exports.find("return Vpv::CreateRenderer(") != std::string::npos, L"exports delegates to Vpv::CreateRenderer");
			Assert::IsTrue(FactoryCannotBypassVpv(exports),
				L"Bill's constructor call must be unreachable: VP-V's return comes first and unconditionally in the try block");
			Assert::IsTrue(exports.find("new Vpv::Renderer") == std::string::npos && exports.find("new Renderer(") == std::string::npos,
				L"LibplaceboPluginExports.cpp must not bypass Vpv::CreateRenderer");

			// Negative controls for FactoryCannotBypassVpv.
			const std::string vpvLine = "\t\treturn Vpv::CreateRenderer(*callback, rendererGeneration, videoHwnd, timingClock,\r\n"
				"\t\t\tuseFrameQueue, frameQueueMaxSize, videoConversionOverride); // VPV-HOOK\r\n";
			const std::string billLines = "\t\treturn new LibplaceboVideoRenderer(\r\n\t\t\t*callback,\r\n\t\t\tvideoConversionOverride);\r\n";
			const std::string open = "\ttry\r\n\t{\r\n";
			const std::string close = "\t}\r\n\tcatch (...)\r\n\t{\r\n\t}\r\n";
			Assert::IsTrue(FactoryCannotBypassVpv(open + vpvLine + billLines + close), L"control: the agreed form passes");
			Assert::IsFalse(FactoryCannotBypassVpv(open + "#ifdef VPV_RENDERER_FACTORY // VPV-HOOK\r\n" + vpvLine +
				"#else // VPV-HOOK\r\n" + billLines + "#endif // VPV-HOOK\r\n" + close), L"control: an #ifdef switch is rejected");
			Assert::IsFalse(FactoryCannotBypassVpv(open + billLines + vpvLine + close), L"control: Bill's call first is rejected");
			Assert::IsFalse(FactoryCannotBypassVpv(open + "\t\tif (useFrameQueue)\r\n" + vpvLine + billLines + close),
				L"control: a conditional VP-V return is rejected");
			Assert::IsFalse(FactoryCannotBypassVpv(open + vpvLine + "\t\tLog();\r\n" + billLines + close),
				L"control: a second statement between the returns is rejected");
			Assert::IsFalse(FactoryCannotBypassVpv(open + billLines + close), L"control: no VP-V return is rejected");
			Assert::IsFalse(FactoryCannotBypassVpv(open + vpvLine + billLines + close + "auto* r = new LibplaceboVideoRenderer(cb);\r\n"),
				L"control: a second Bill construction elsewhere is rejected");

			const size_t exportsNullCheck = exports.find("if (!callback)");
			const size_t exportsVpvCall = exports.find("return Vpv::CreateRenderer(*callback,");
			Assert::IsTrue(exportsNullCheck != std::string::npos && exportsVpvCall != std::string::npos,
				L"LibplaceboPluginExports.cpp checks null callback before delegating by reference to Vpv::CreateRenderer");
			Assert::IsTrue(exportsNullCheck < exportsVpvCall,
				L"null callback must be rejected in Bill's export entry before dereferencing *callback into Vpv::CreateRenderer");

			const std::string factory = SettingsTestSupport::ReadFile(Native("src/VP-V/modules/control/renderer/VpvRenderer.cpp"));
			const size_t fn = factory.find("IVideoRenderer* CreateRenderer(");
			Assert::IsTrue(fn != std::string::npos, L"CreateRenderer definition found");
			const size_t gate = factory.find("AttachedForCreate()", fn);
			const size_t build = factory.find("new Renderer(", fn);
			Assert::IsTrue(gate != std::string::npos && build != std::string::npos);
			Assert::IsTrue(gate < build,
				L"the attach gate must come before Vpv::Renderer construction");
		}

		TEST_METHOD(ScannerFlagsEveryWayToKeepAResult)
		{
			// A member assigned from Query, with and without the namespace.
			Assert::AreEqual(size_t(1), FindCachedQueries("m_led = Vpv::Query<Vpv::IVpvLed>(renderer);").size());
			Assert::AreEqual(size_t(1), FindCachedQueries("\tstatus_ = Query<IVpvStatus>(r);").size());
			// A static.
			Assert::AreEqual(size_t(1), FindCachedQueries("static auto* led = Vpv::Query<Vpv::IVpvLed>(r);").size());
			// A lambda capture initialised from it.
			Assert::AreEqual(size_t(1), FindCachedQueries("auto f = [led = Vpv::Query<Vpv::IVpvLed>(r)]() { return led != nullptr; };").size());
			// A member or static pointer of an interface type.
			Assert::AreEqual(size_t(1), FindCachedQueries("\tVpv::IVpvStatus* m_status = nullptr;").size());
			Assert::AreEqual(size_t(1), FindCachedQueries("\tIVpvLed* led_;").size());
			Assert::AreEqual(size_t(1), FindCachedQueries("static Vpv::IVpvModules* modules;").size());
			// More than one line: each bad line is reported with its number.
			const std::vector<std::string> two = FindCachedQueries("int a;\nm_x = Vpv::Query<Vpv::IVpvLed>(r);\nint b;\nIVpvLed* m_y;\n");
			Assert::AreEqual(size_t(2), two.size());
			Assert::IsTrue(two[0].compare(0, 2, "2:") == 0);
			Assert::IsTrue(two[1].compare(0, 2, "4:") == 0);
		}

		TEST_METHOD(ScannerAcceptsUseAtTheCallSite)
		{
			Assert::AreEqual(size_t(0), FindCachedQueries("Vpv::IVpvLed* i = Vpv::Query<Vpv::IVpvLed>(renderer);").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("if (Vpv::IVpvLed* i = Vpv::Query<Vpv::IVpvLed>(renderer)) i->ResumeAfterTest();").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("const bool ok = Vpv::Query<Vpv::IVpvStatus>(r) != nullptr;").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("return static_cast<IVpvModules*>(&modules_);").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("void* Query(const char* iid) override").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("// m_led = Vpv::Query<Vpv::IVpvLed>(r);  (a comment)").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("explicit ModulesImpl(Host& h) : host(h) {}").size());
			Assert::AreEqual(size_t(0), FindCachedQueries("").size());
		}
	};
}
