#include "pch.h"
#include "CppUnitTest.h"
#include <VP-V/modules/output/presentation/DisplayTopologyPolicy.h>

// audit 2026-10-16: host-GUI audit helpers - general N*1000/1001 refresh
// canonicalisation and startup display-recovery quarantine.

#include <DisplayTopologySession.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <cmath>
#include <fstream>
#include <sstream>
#include <string>

#include <windows.h>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	TEST_CLASS(GuiAuditTests)
	{
	public:
		TEST_METHOD(CanonicalRefreshSnapsEveryFractionalFamily)
		{
			const double tolerance = 1e-9;
			Assert::AreEqual(23.976, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(24000.0 / 1001.0), tolerance);
			Assert::AreEqual(29.97, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(30000.0 / 1001.0), tolerance);
			Assert::AreEqual(59.94, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(60000.0 / 1001.0), tolerance);
			Assert::AreEqual(47.952, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(48000.0 / 1001.0), tolerance);
			Assert::AreEqual(119.88, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(120000.0 / 1001.0), tolerance);
			Assert::AreEqual(239.76, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(240000.0 / 1001.0), tolerance);
			// Measured rates inside the 0.01 Hz window snap too.
			Assert::AreEqual(23.976, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(23.971), tolerance);
			Assert::AreEqual(59.94, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(59.948), tolerance);
		}

		TEST_METHOD(CanonicalRefreshLeavesIntegerAndOtherRatesUnchanged)
		{
			const double tolerance = 1e-12;
			for (const double rate : { 24.0, 25.0, 30.0, 48.0, 50.0, 60.0, 100.0, 120.0, 144.0, 240.0,
				23.95, 59.9, 74.97, 0.0, -1.0, 5.0 })
			{
				Assert::AreEqual(rate, Vpv::DisplayTopologyPolicy::CanonicalRefreshRateHz(rate), tolerance);
			}
		}

		TEST_METHOD(StartupRecoveryQuarantinesUnreadableRecordAndKeepsOtherKeys)
		{
			// The record cannot decode, so no SetDisplayConfig call is made.
			VpvTestSupport::ScopedTempFile tempFile(
				VpvTestSupport::UniqueTempPath("vp-gui-audit-display-recovery", ".state"));
			const std::string& path = tempFile.path;
			{
				std::ofstream file(path, std::ios::out | std::ios::trunc);
				file << "# Managed by VideoProcessor.\n"
					"profile.viewport: scope\n"
					"display_recovery.v1: DEADBEEF\n";
			}
			Assert::IsTrue(DisplayTopologySession::HasPendingRecovery(path));

			bool restored = true;
			bool quarantined = false;
			std::string error;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
				path, "test", restored, quarantined, error));
			Assert::IsFalse(restored);
			Assert::IsTrue(quarantined);
			Assert::IsFalse(error.empty());
			Assert::IsFalse(DisplayTopologySession::HasPendingRecovery(path));

			std::ifstream input(path);
			std::stringstream contents;
			contents << input.rdbuf();
			input.close();
			const std::string text = contents.str();
			Assert::IsTrue(text.find("profile.viewport: scope") != std::string::npos);
			const size_t quarantinedKey = text.find("display_recovery.v1.quarantined-");
			Assert::IsTrue(quarantinedKey != std::string::npos);
			Assert::IsTrue(text.find(": DEADBEEF", quarantinedKey) != std::string::npos);
		}

		TEST_METHOD(StartupRecoveryWithoutRecordIsANoOp)
		{
			VpvTestSupport::ScopedTempFile tempFile(
				VpvTestSupport::UniqueTempPath("vp-gui-audit-display-recovery-empty", ".state"));
			const std::string& path = tempFile.path;
			bool restored = true;
			bool quarantined = true;
			std::string error;
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
				path, "test", restored, quarantined, error));
			Assert::IsFalse(restored);
			Assert::IsFalse(quarantined);
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(VpvDisplaySessionRoutesThroughUtf8DisplayTopologyPolicy)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(VpvDisplaySessionRoutesThroughUtf8DisplayTopologyPolicy)
		{
			std::string repoPath = __FILE__;
			for (size_t i = 0; i < repoPath.size(); ++i)
			{
				if (repoPath[i] == '/')
					repoPath[i] = '\\';
			}
			const size_t testsPos = repoPath.rfind("\\src\\VP-V\\tests\\");
			Assert::IsTrue(testsPos != std::string::npos, L"__FILE__ did not contain \\src\\VP-V\\tests\\");
			const std::string sessionSourcePath =
				repoPath.substr(0, testsPos) + "\\src\\VP-V\\gui\\VpvDisplaySession.cpp";
			std::ifstream sessionFile(sessionSourcePath.c_str(), std::ios::in | std::ios::binary);
			Assert::IsTrue(sessionFile.is_open(), L"failed to open src\\VP-V\\gui\\VpvDisplaySession.cpp");
			std::stringstream sessionBuffer;
			sessionBuffer << sessionFile.rdbuf();
			sessionFile.close();
			const std::string source = sessionBuffer.str();
			Assert::IsFalse(source.empty(), L"VpvDisplaySession.cpp content is empty");

			std::string stripped;
			stripped.reserve(source.size());
			for (size_t i = 0; i < source.size();)
			{
				const char c = source[i];
				const bool isDigitSep = (c == '\'') && i > 0 && i + 1 < source.size() &&
					((source[i - 1] >= '0' && source[i - 1] <= '9') ||
						(source[i - 1] >= 'a' && source[i - 1] <= 'f') ||
						(source[i - 1] >= 'A' && source[i - 1] <= 'F'));
				if (c == '"' || (c == '\'' && !isDigitSep))
				{
					const char quote = c;
					stripped.push_back(c);
					++i;
					while (i < source.size())
					{
						const char q = source[i];
						stripped.push_back(q);
						++i;
						if (q == '\\' && i < source.size())
						{
							stripped.push_back(source[i]);
							++i;
						}
						else if (q == quote || q == '\n')
						{
							break;
						}
					}
				}
				else if (c == '/' && i + 1 < source.size() && source[i + 1] == '/')
				{
					i += 2;
					while (i < source.size() && source[i] != '\n')
						++i;
				}
				else if (c == '/' && i + 1 < source.size() && source[i + 1] == '*')
				{
					i += 2;
					while (i + 1 < source.size() && !(source[i] == '*' && source[i + 1] == '/'))
						++i;
					i = (i + 1 < source.size()) ? (i + 2) : source.size();
					stripped.push_back(' ');
				}
				else
				{
					stripped.push_back(c);
					++i;
				}
			}

			Assert::IsTrue(stripped.find("DisplayTopologySession::") == std::string::npos,
				L"VpvDisplaySession.cpp still calls narrow DisplayTopologySession::");
			Assert::IsTrue(stripped.find("DisplayTopologyPolicy::HasPendingRecovery") != std::string::npos,
				L"VpvDisplaySession.cpp missing DisplayTopologyPolicy::HasPendingRecovery");
			Assert::IsTrue(stripped.find("DisplayTopologyPolicy::BeginTargetOnly") != std::string::npos,
				L"VpvDisplaySession.cpp missing DisplayTopologyPolicy::BeginTargetOnly");
			Assert::IsTrue(stripped.find("DisplayTopologyPolicy::RestorePending") != std::string::npos,
				L"VpvDisplaySession.cpp missing DisplayTopologyPolicy::RestorePending");
			Assert::IsTrue(stripped.find("DisplayTopologyPolicy::RecoverPendingAtStartup") != std::string::npos,
				L"VpvDisplaySession.cpp missing DisplayTopologyPolicy::RecoverPendingAtStartup");

			const std::wstring wideDir = VpvTestSupport::UniqueTempDirW(L"vp-gui-utf8-\u00E9-\u65E5\u672C");
			const std::wstring wideFile = wideDir + L"\\state-\u00E9.cfg";
			struct WideCleanup
			{
				std::wstring dir;
				std::wstring file;
				~WideCleanup()
				{
					if (!file.empty())
					{
						DeleteFileW((file + L".tmp").c_str());
						DeleteFileW((file + L".display.tmp").c_str());
						DeleteFileW(file.c_str());
					}
					if (!dir.empty())
						RemoveDirectoryW(dir.c_str());
				}
			} cleanup;
			cleanup.dir = wideDir;
			cleanup.file = wideFile;

			const int utf8Bytes = WideCharToMultiByte(
				CP_UTF8, 0, wideFile.c_str(), static_cast<int>(wideFile.size()),
				nullptr, 0, nullptr, nullptr);
			Assert::IsTrue(utf8Bytes > 0, L"WideCharToMultiByte size query failed");
			std::string utf8File(static_cast<size_t>(utf8Bytes), '\0');
			const int writtenBytes = WideCharToMultiByte(
				CP_UTF8, 0, wideFile.c_str(), static_cast<int>(wideFile.size()),
				&utf8File[0], utf8Bytes, nullptr, nullptr);
			Assert::AreEqual(utf8Bytes, writtenBytes);

			{
				std::ofstream stateOut(wideFile.c_str(), std::ios::out | std::ios::trunc);
				Assert::IsTrue(stateOut.is_open(), L"failed to create wide non-ASCII state file");
				stateOut << "profile.viewport: scope\n"
					"display_recovery.v1: DEADBEEF\n";
				stateOut.flush();
				Assert::IsTrue(stateOut.good(), L"failed to write wide non-ASCII state file");
			}

			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8File),
				L"HasPendingRecovery missed non-ASCII UTF-8 state file");

			bool restored = true;
			std::string error;
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RestorePending(
				utf8File, "gui-utf8-test", restored, error),
				L"RestorePending must fail on undecodable UTF-8 state record rather than silently missing file");
			Assert::IsFalse(restored);
			Assert::IsFalse(error.empty());
			Assert::IsTrue(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8File),
				L"RestorePending must retain undecodable pending record");

			restored = true;
			bool quarantined = false;
			error.clear();
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::RecoverPendingAtStartup(
				utf8File, "gui-utf8-startup", restored, quarantined, error));
			Assert::IsFalse(restored);
			Assert::IsTrue(quarantined, L"RecoverPendingAtStartup must quarantine undecodable UTF-8 record");
			Assert::IsFalse(error.empty());
			Assert::IsFalse(Vpv::DisplayTopologyPolicy::HasPendingRecovery(utf8File),
				L"quarantined UTF-8 record must no longer report pending recovery");

			{
				std::ifstream stateIn(wideFile.c_str());
				Assert::IsTrue(stateIn.is_open(), L"failed to reopen quarantined wide state file");
				std::stringstream stateContents;
				stateContents << stateIn.rdbuf();
				stateIn.close();
				const std::string text = stateContents.str();
				Assert::IsTrue(text.find("profile.viewport: scope") != std::string::npos);
				const size_t quarantinedKey = text.find("display_recovery.v1.quarantined-");
				Assert::IsTrue(quarantinedKey != std::string::npos);
				Assert::IsTrue(text.find(": DEADBEEF", quarantinedKey) != std::string::npos);
			}

			DeleteFileW((wideFile + L".tmp").c_str());
			DeleteFileW((wideFile + L".display.tmp").c_str());
			DeleteFileW(wideFile.c_str());
			RemoveDirectoryW(wideDir.c_str());
			cleanup.file.clear();
			cleanup.dir.clear();
		}
	};
}
