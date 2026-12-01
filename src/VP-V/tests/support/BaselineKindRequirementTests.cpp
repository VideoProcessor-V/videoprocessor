// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// W6 fix A1 (tests-tools H1): the reference-DLL kinds of the identity tests (OriginalPathwayByteIdenticalToBill,
// ByteIdenticalToTheR6BaselineWithThePlaceholdersOff, both through HardwarePrerequisites::BaselineRendererOrSkip)
// fail under VP_TEST_REQUIRE_HARDWARE=1, which the chain gate sets. CPU only: no renderer, no device; the "DLL" probed
// is kernel32.dll (present, without the renderer's API export).
#include "CppUnitTest.h"
#include "HardwarePrerequisites.h"
#include "BaselineRenderer.h"

#include <windows.h>

#include <cstdlib>
#include <fstream>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace
{
	// Saves a variable, clears it, and restores it at scope end.
	struct EnvGuard
	{
		const char* name;
		bool had = false;
		std::string saved;
		explicit EnvGuard(const char* n) : name(n)
		{
			char* v = nullptr;
			size_t size = 0;
			if (_dupenv_s(&v, &size, name) == 0 && v) { had = true; saved = v; }
			std::free(v);
			_putenv_s(name, "");
		}
		~EnvGuard() { _putenv_s(name, had ? saved.c_str() : ""); }
		void Set(const char* v) { _putenv_s(name, v); }
	};

	const char* const kProbeEnv = "VP_TEST_A1_BASELINE_PROBE_DLL";

	std::string SystemDll(const char* file)
	{
		char dir[MAX_PATH] = {};
		GetSystemDirectoryA(dir, MAX_PATH);
		return std::string(dir) + "\\" + file;
	}
}

namespace Tests
{
	TEST_CLASS(BaselineKindRequirementTests)
	{
	public:
		TEST_METHOD(BaselineKindsHaveTheGateMarkersAndTheHardwareRequirement)
		{
			using HP = HardwarePrerequisites::Kind;
			Assert::AreEqual(std::string("SKIP-NO-BASELINE"), std::string(HardwarePrerequisites::KindMarker(HP::Baseline)));
			Assert::AreEqual(std::string("SKIP-INCOMPATIBLE-BASELINE"),
				std::string(HardwarePrerequisites::KindMarker(HP::BaselineIncompatible)));
			Assert::AreEqual(std::string("VP_TEST_REQUIRE_HARDWARE"), std::string(HardwarePrerequisites::KindEnvName(HP::Baseline)));
			Assert::AreEqual(std::string("VP_TEST_REQUIRE_HARDWARE"),
				std::string(HardwarePrerequisites::KindEnvName(HP::BaselineIncompatible)));

			EnvGuard all("VP_TEST_REQUIRE_ALL");
			EnvGuard hw("VP_TEST_REQUIRE_HARDWARE");
			EnvGuard corpus("VP_TEST_REQUIRE_CORPUS");
			// Not required on an ordinary run: the marker is logged and the test returns.
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Baseline), L"no REQUIRE env: Baseline only skips");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::BaselineIncompatible), L"no REQUIRE env: Incompatible only skips");
			// The chain gate's VP_TEST_REQUIRE_HARDWARE=1 arms both (the W1 behaviour restored).
			hw.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Baseline), L"REQUIRE_HARDWARE arms Kind::Baseline");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::BaselineIncompatible), L"REQUIRE_HARDWARE arms Kind::BaselineIncompatible");
			// No other kind is weakened or widened: Corpus still means an optional input and is not armed by it.
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Corpus), L"REQUIRE_HARDWARE does not arm Corpus");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Hardware), L"negative control: Kind::Hardware armed");
			hw.Set("");
			corpus.Set("1");
			Assert::IsFalse(HardwarePrerequisites::Required(HP::Baseline), L"REQUIRE_CORPUS does not arm Baseline");
			corpus.Set("");
			all.Set("1");
			Assert::IsTrue(HardwarePrerequisites::Required(HP::Baseline), L"REQUIRE_ALL arms Baseline");
		}

		TEST_METHOD(BaselineRendererProblemClassifiesMissingAndIncompatibleDlls)
		{
			using HP = HardwarePrerequisites::Kind;
			EnvGuard probe(kProbeEnv);
			std::string path;
			HP kind = HP::Hardware;

			// Unset: Kind::Baseline.
			Assert::IsFalse(HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 34, path, kind).empty());
			Assert::IsTrue(kind == HP::Baseline, L"unset variable -> Kind::Baseline");
			// A path that does not exist: Kind::Baseline.
			char temp[MAX_PATH] = {};
			GetTempPathA(MAX_PATH, temp);
			const std::string missing = std::string(temp) + "no-such-folder-a1\\VideoProcessorVPRenderer.dll";
			probe.Set(missing.c_str());
			kind = HP::Hardware;
			Assert::IsFalse(HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 34, path, kind).empty());
			Assert::IsTrue(kind == HP::Baseline, L"missing file -> Kind::Baseline");
			// A DLL without the renderer's API export (API reads 0): Kind::BaselineIncompatible.
			const std::string kernel = SystemDll("kernel32.dll");
			probe.Set(kernel.c_str());
			kind = HP::Hardware;
			const std::string incompatible = HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 34, path, kind);
			Assert::IsTrue(kind == HP::BaselineIncompatible, L"other API -> Kind::BaselineIncompatible");
			Assert::IsTrue(incompatible.find("renderer API 0, harness 34") != std::string::npos,
				std::wstring(incompatible.begin(), incompatible.end()).c_str());
			// Positive control: the same DLL is accepted when the expected API equals what it reports (0).
			Assert::IsTrue(HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 0, path, kind).empty(), L"matching API -> runs");
			Assert::AreEqual(kernel, path, L"path returned");

			// SHOULD-9: an unloadable/corrupt file must fail with Kind::BaselineIncompatible and the Win32 error
			// from LoadLibraryExA even when expectedApi == 0 (never swallowed as API 0).
			struct ScopedTempFile
			{
				std::string file;
				~ScopedTempFile() { if (!file.empty()) DeleteFileA(file.c_str()); }
			};
			ScopedTempFile corrupt{ std::string(temp) + "vp-a1-corrupt-baseline-" + std::to_string(GetCurrentProcessId()) + ".dll" };
			{
				std::ofstream out(corrupt.file, std::ios::binary | std::ios::trunc);
				out << "not a valid PE image";
			}
			probe.Set(corrupt.file.c_str());
			kind = HP::Hardware;
			const std::string loadErrZero = HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 0, path, kind);
			Assert::IsTrue(kind == HP::BaselineIncompatible, L"unloadable file -> Kind::BaselineIncompatible");
			Assert::IsTrue(loadErrZero.find("cannot load baseline DLL ") != std::string::npos,
				std::wstring(loadErrZero.begin(), loadErrZero.end()).c_str());
			Assert::IsTrue(loadErrZero.find("(Win32 error ") != std::string::npos,
				std::wstring(loadErrZero.begin(), loadErrZero.end()).c_str());
			Assert::IsTrue(loadErrZero.find("renderer API 0") == std::string::npos,
				L"LoadLibraryExA failure must not be misreported as renderer API 0");
			kind = HP::Hardware;
			const std::string loadErr34 = HardwarePrerequisites::BaselineRendererProblem(kProbeEnv, 34, path, kind);
			Assert::IsTrue(kind == HP::BaselineIncompatible);
			Assert::IsTrue(loadErr34.find("cannot load baseline DLL ") != std::string::npos &&
				loadErr34.find("(Win32 error ") != std::string::npos,
				std::wstring(loadErr34.begin(), loadErr34.end()).c_str());
		}

		TEST_METHOD(BaselineRendererOrSkipReturnsFalseWithoutTheRequirement)
		{
			EnvGuard all("VP_TEST_REQUIRE_ALL");
			EnvGuard hw("VP_TEST_REQUIRE_HARDWARE");
			EnvGuard probe(kProbeEnv);
			std::string path;
			// Not required: logs SKIP-NO-BASELINE / SKIP-INCOMPATIBLE-BASELINE and returns false (never throws).
			Assert::IsFalse(HardwarePrerequisites::BaselineRendererOrSkip("BaselineKindRequirementTests", kProbeEnv, 34, path));
			const std::string kernel = SystemDll("kernel32.dll");
			probe.Set(kernel.c_str());
			Assert::IsFalse(HardwarePrerequisites::BaselineRendererOrSkip("BaselineKindRequirementTests", kProbeEnv, 34, path));
			Assert::IsTrue(HardwarePrerequisites::BaselineRendererOrSkip("BaselineKindRequirementTests", kProbeEnv, 0, path));
		}
	};
}
