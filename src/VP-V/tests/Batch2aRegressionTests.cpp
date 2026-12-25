// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Batch 2A regression test suite covering prod commit b61b9a3b1:
//   - F7:     StartupConfigSplit::OfferSplitForConfigPath prompt, backup-first, rollback, sidecar preservation
//   - F14:    Empty-section cleanup preserves '=' settings and ';' / '#' comments (Qt TU boundary noted)
//   - F15/CT-32: Sidecar base-first / profile-second ordering + DefaultSectionNotAppliedWarning
//   - F72/F173:  Queue delay preserved on non-low-latency queues, cleared on [queue.low_latency]
//   - F106/F107: Shared-key migration, uncopied VP-V key warning, real DLL lanczos->auto / white_noise->blue_noise
//   - F44/F118/F54/F161/F11/F141/F12/F179: Engine defaults, HDR deband yield, TdV2 note, SourceRateHz,
//                                          preCreditQueueTarget, FallbackCatalog + FallbackPlainText IDs
//   - F77/F125:  libplacebo-388 opt-in BTB/WTW & dark-scene peak clamp switches (default off, Bill exact)
//   - B13:       OutputSegments::AppendDebugOutputStampHook / DestroyDebugOutputStampHook gating, order, update, teardown

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigEditorCore.h>
#include <ConfigFile.h>
#include <DebugLog.h>
#include <DisplayRuleExpression.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>

#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/gui/VpvShutdownAndRetry.h>
#include <VP-V/modules/control/config/StartupConfigSplit.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvProfileQueueAdvice.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/diagnostics/FrameStamp.h>
#include <VP-V/modules/control/diagnostics/FrameStampShader.h>
#include <VP-V/modules/drive/led_compensation/DynamicDriveHost.h>
#include <VP-V/modules/drive/led_compensation/LedDriveConfig.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/repair/deband/DebandYield.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleSettings.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>
#include <VideoState.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>

#include <Windows.h>

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <iterator>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Batch2aRegressionTestsNs
{
	namespace
	{
		struct ScopedTempDirW
		{
			std::wstring dir;
			explicit ScopedTempDirW(const wchar_t* prefix)
			{
				wchar_t tempRoot[MAX_PATH] = {};
				Assert::IsTrue(GetTempPathW(ARRAYSIZE(tempRoot), tempRoot) != 0, L"GetTempPathW failed");
				wchar_t candidate[MAX_PATH] = {};
				Assert::IsTrue(GetTempFileNameW(tempRoot, prefix, 0, candidate) != 0, L"GetTempFileNameW failed");
				DeleteFileW(candidate);
				Assert::IsTrue(CreateDirectoryW(candidate, nullptr) != FALSE, L"CreateDirectoryW failed");
				dir = candidate;
			}
			~ScopedTempDirW()
			{
				if (dir.empty())
					return;
				WIN32_FIND_DATAW fd{};
				HANDLE h = FindFirstFileW((dir + L"\\*").c_str(), &fd);
				if (h != INVALID_HANDLE_VALUE)
				{
					do
					{
						if (wcscmp(fd.cFileName, L".") != 0 && wcscmp(fd.cFileName, L"..") != 0)
							DeleteFileW((dir + L"\\" + fd.cFileName).c_str());
					} while (FindNextFileW(h, &fd));
					FindClose(h);
				}
				RemoveDirectoryW(dir.c_str());
			}
			std::wstring Child(const wchar_t* name) const { return dir + L"\\" + name; }
			ScopedTempDirW(const ScopedTempDirW&) = delete;
			ScopedTempDirW& operator=(const ScopedTempDirW&) = delete;
		};

		void WriteBytesW(const std::wstring& path, const std::string& bytes)
		{
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			Assert::IsTrue(out.is_open(), L"failed to open temp file for write");
			out.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
			Assert::IsTrue(out.good(), L"failed to write temp file");
		}

		std::string ReadBytesW(const std::wstring& path)
		{
			std::ifstream in(path, std::ios::binary);
			Assert::IsTrue(in.is_open(), L"failed to open temp file for read");
			return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}

		bool FileExistsW(const std::wstring& path)
		{
			const DWORD attr = GetFileAttributesW(path.c_str());
			return attr != INVALID_FILE_ATTRIBUTES && (attr & FILE_ATTRIBUTE_DIRECTORY) == 0;
		}

		std::vector<std::wstring> FindBackupFilesW(const std::wstring& dir, const std::wstring& pattern)
		{
			std::vector<std::wstring> out;
			WIN32_FIND_DATAW fd{};
			HANDLE h = FindFirstFileW((dir + L"\\" + pattern).c_str(), &fd);
			if (h != INVALID_HANDLE_VALUE)
			{
				do
				{
					if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) == 0)
						out.push_back(dir + L"\\" + fd.cFileName);
				} while (FindNextFileW(h, &fd));
				FindClose(h);
			}
			return out;
		}

		std::string ReadRepoFile(const std::string& relPath)
		{
			const std::string fullPath = SettingsTestSupport::RepoRoot() + "\\" + relPath;
			std::ifstream in(fullPath, std::ios::binary);
			Assert::IsTrue(in.is_open(),
				(std::wstring(L"Batch2A: failed to open ") + std::wstring(fullPath.begin(), fullPath.end())).c_str());
			return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
		}

		struct ScopedLatchReset
		{
			ScopedLatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			~ScopedLatchReset() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
		};

		struct ScopedEnvVar
		{
			std::string name;
			bool hadValue = false;
			std::string oldValue;

			explicit ScopedEnvVar(const char* varName) : name(varName)
			{
				char* buf = nullptr;
				size_t len = 0;
				if (_dupenv_s(&buf, &len, name.c_str()) == 0 && buf != nullptr)
				{
					hadValue = true;
					oldValue = buf;
					std::free(buf);
				}
			}
			void Set(const char* value) const
			{
				Assert::AreEqual(0, _putenv_s(name.c_str(), value ? value : ""), L"_putenv_s failed");
			}
			~ScopedEnvVar()
			{
				_putenv_s(name.c_str(), hadValue ? oldValue.c_str() : "");
			}
			ScopedEnvVar(const ScopedEnvVar&) = delete;
			ScopedEnvVar& operator=(const ScopedEnvVar&) = delete;
		};

		bool ContainsId(const std::vector<std::string>& ids, const std::string& target)
		{
			return std::find(ids.begin(), ids.end(), target) != ids.end();
		}

		struct ScopedDebugLogCapture
		{
			static std::mutex& Mtx() { static std::mutex m; return m; }
			static std::string& Buf() { static std::string s; return s; }
			static void __cdecl Sink(const char* msg)
			{
				if (!msg) return;
				std::lock_guard<std::mutex> lock(Mtx());
				Buf() += msg;
				Buf() += '\n';
			}
			ScopedDebugLogCapture()
			{
				{ std::lock_guard<std::mutex> lock(Mtx()); Buf().clear(); }
				DebugLog::SetExternalSink(&Sink);
			}
			~ScopedDebugLogCapture() { DebugLog::SetExternalSink(nullptr); }
			void Clear() const { std::lock_guard<std::mutex> lock(Mtx()); Buf().clear(); }
			std::string Text() const { std::lock_guard<std::mutex> lock(Mtx()); return Buf(); }
		};

		std::shared_ptr<const UnifiedProfileRuntime::Snapshot> BuildQueueSnapshot(
			const SettingsTestSupport::ScopedSplitConfigDir& cfg)
		{
			ConfigFile config;
			Assert::IsTrue(config.Load(cfg.hostPath, ConfigFile::ReadPolicy::Fresh), L"fixture config failed to load");
			UnifiedProfileRuntime::Runtime runtime;
			std::string error;
			Assert::IsTrue(runtime.Initialize(config, {}, error),
				std::wstring(error.begin(), error.end()).c_str());
			const auto snap = runtime.GetSnapshot();
			Assert::IsTrue(static_cast<bool>(snap), L"runtime snapshot must be non-null");
			return snap;
		}
	}

	TEST_CLASS(Batch2aRegressionTests)
	{
	public:
		// F7: OfferSplitForConfigPath leaves host file untouched on No, aborts on backup failure
		// with zero writes, and on Yes creates .before-split.*.bak + sibling vpv.cfg + clean Bill host file.
		TEST_METHOD(Batch2a_F7_StartupConfigSplitPromptBackupAndRollback)
		{
			const std::string mixedText =
				"[general]\n"
				"renderer: VP Renderer\n"
				"[vprenderer.Default]\n"
				"quality: high\n"
				"[vpv]\n"
				"pipeline_original_pathway: off\n"
				"deband_vp: on\n";

			ScopedTempDirW dir(L"b2f7");
			const std::wstring hostPath = dir.Child(L"VideoProcessor.cfg");
			const std::wstring sidecarPath = dir.Child(L"vpv.cfg");
			WriteBytesW(hostPath, mixedText);

			// Negative control 1: user says No -> Declined, zero writes, no backup, no vpv.cfg.
			{
				bool prompted = false;
				std::string msg;
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostPath,
					[&](const std::wstring& h, const std::wstring& s) {
						prompted = true;
						Assert::AreEqual(hostPath, h);
						Assert::AreEqual(sidecarPath, s);
						return false;
					},
					nullptr,
					&msg);
				Assert::IsTrue(prompted, L"F7: prompt must be invoked for mixed config");
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::Declined,
					L"F7 negative control: declining prompt must return Declined");
				Assert::IsFalse(msg.empty(), L"F7: declined split must emit clear message");
				Assert::AreEqual(mixedText, ReadBytesW(hostPath),
					L"F7 negative control: declining prompt must leave host file byte-identical");
				Assert::IsFalse(FileExistsW(sidecarPath), L"F7: declining prompt must not create vpv.cfg");
				Assert::AreEqual<size_t>(0u, FindBackupFilesW(dir.dir, L"*.before-split.*.bak").size(),
					L"F7: declining prompt must not create backup file");
			}

			// Negative control 2: backup fails -> BackupFailed, zero writes, no vpv.cfg.
			{
				bool backupAttempted = false;
				std::string msg;
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostPath,
					[](const std::wstring&, const std::wstring&) { return true; },
					[&](const std::wstring&, const std::wstring&, unsigned long& errOut) {
						backupAttempted = true;
						errOut = ERROR_ACCESS_DENIED;
						return false;
					},
					&msg);
				Assert::IsTrue(backupAttempted, L"F7: backup hook must run before writing any file");
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::BackupFailed,
					L"F7 negative control: failed backup must abort split");
				Assert::IsTrue(msg.find("backup failed") != std::string::npos,
					L"F7: failed backup message must explain why split aborted");
				Assert::AreEqual(mixedText, ReadBytesW(hostPath),
					L"F7 negative control: failed backup must leave host file byte-identical");
				Assert::IsFalse(FileExistsW(sidecarPath), L"F7: failed backup must not create vpv.cfg");
			}

			// Positive path: user says Yes with default backup -> .before-split.*.bak + vpv.cfg + clean host file.
			{
				std::string msg;
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostPath,
					[](const std::wstring&, const std::wstring&) { return true; },
					Vpv::StartupConfigSplit::BackupFn(),
					&msg);
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::Completed,
					L"F7: accepted split with working backup must succeed");

				const auto backups = FindBackupFilesW(dir.dir, L"VideoProcessor.cfg.before-split.*.bak");
				Assert::AreEqual<size_t>(1u, backups.size(),
					L"F7: split must save exactly one .before-split.*.bak backup copy");
				Assert::AreEqual(mixedText, ReadBytesW(backups[0]),
					L"F7: backup file must preserve original mixed bytes exactly");

				Assert::IsTrue(FileExistsW(sidecarPath), L"F7: split must create sibling vpv.cfg");
				const std::string vpvBytes = ReadBytesW(sidecarPath);
				const std::string billBytes = ReadBytesW(hostPath);
				Assert::IsTrue(vpvBytes.find("deband_vp") != std::string::npos,
					L"F7: vpv.cfg must contain VP-V-owned deband_vp key");
				Assert::IsTrue(billBytes.find("[general]") != std::string::npos &&
					billBytes.find("quality: high") != std::string::npos,
					L"F7: clean Bill host file must retain Bill sections and keys");
				Assert::IsTrue(billBytes.find("deband_vp") == std::string::npos,
					L"F7: clean Bill host file must strip VP-V-owned keys");
			}

			// Negative control 3: running split again while vpv.cfg exists must not overwrite either file.
			{
				const std::string billBefore = ReadBytesW(hostPath);
				const std::string vpvBefore = ReadBytesW(sidecarPath);
				WriteBytesW(hostPath, mixedText);
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostPath,
					[](const std::wstring&, const std::wstring&) {
						Assert::Fail(L"F7: must not prompt when sibling vpv.cfg already exists");
						return true;
					});
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::SidecarAlreadyExists,
					L"F7: existing vpv.cfg must prevent overwriting sidecar");
				Assert::AreEqual(vpvBefore, ReadBytesW(sidecarPath),
					L"F7: existing vpv.cfg must remain untouched");
				(void)billBefore;
			}
		}

		// F15 / CT-32: sidecar base-first / profile-second ordering + DefaultSectionNotAppliedWarning.
		// (Note: F14 empty-section cleanup is tested directly via Vpv::FoldLegacyInputPolicy in VpvConfigTests.cpp.)
		TEST_METHOD(Batch2a_F15_CT32_SidecarBaseFirstProfileSecondAndDefaultWarning)
		{
			// Part 1: SelectSidecarRendererSections picks .default when condition misses, specific profile when it hits,
			// and ignores non-default sections without when:.
			SettingsTestSupport::ScopedSplitConfigDir cfg(
				"b2f15",
				"[general]\nrenderer: VP Renderer\n",
				"[vprenderer.scaling.default]\n"
				"deband_vp: off\n"
				"[vprenderer.scaling.cinema]\n"
				"when: $ambient == \"dark\"\n"
				"deband_vp: on\n"
				"[vprenderer.scaling.orphan]\n"
				"deband_vp: on\n");

			ConfigFile vpvCfg;
			Assert::IsTrue(vpvCfg.Load(cfg.vpvPath, ConfigFile::ReadPolicy::Fresh));

			const DisplayRuleExpression::ValueLookup litLookup = [](const std::string& k, std::string& v) {
				if (k == "ambient") { v = "lit"; return true; }
				return false;
			};
			const DisplayRuleExpression::ValueLookup darkLookup = [](const std::string& k, std::string& v) {
				if (k == "ambient") { v = "dark"; return true; }
				return false;
			};

			std::vector<Vpv::ProfileRules::MatchedSection> matched;
			std::string err;
			Assert::IsTrue(Vpv::ProfileRules::SelectSidecarRendererSections(vpvCfg, litLookup, matched, &err));
			Assert::AreEqual<size_t>(1u, matched.size(), L"F15: lit lookup selects only base .default");
			Assert::AreEqual(std::string("vprenderer.scaling.default"), matched[0].section);

			Assert::IsTrue(Vpv::ProfileRules::SelectSidecarRendererSections(vpvCfg, darkLookup, matched, &err));
			Assert::AreEqual<size_t>(1u, matched.size(), L"F15: dark lookup selects winning conditional profile");
			Assert::AreEqual(std::string("vprenderer.scaling.cinema"), matched[0].section);

			// Real runtime base-first / profile-second resolution via ProfileQueueAdvice::ForSnapshot:
			// place [vprenderer.motion.Cinema] BEFORE [vprenderer.motion.Default] in vpv.cfg; Cinema MUST override Default when matched.
			{
				SettingsTestSupport::ScopedSplitConfigDir orderCfg(
					"b2f15ord",
					"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nsdr_target_nits: 100\n[queue.Normal]\ntarget_frames: 3\n",
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.motion.Cinema]\nwhen: $ambient == \"dark\"\ndejudder_strength: 0.8\n"
					"[vprenderer.motion.Default]\ndejudder_strength: 0.0\n");
				ConfigFile orderVpv;
				Assert::IsTrue(orderVpv.Load(orderCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				const auto snap = BuildQueueSnapshot(orderCfg);
				const auto litAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*snap, nullptr, &orderVpv, false, litLookup);
				const auto darkAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*snap, nullptr, &orderVpv, false, darkLookup);
				Assert::AreEqual<size_t>(0u, litAdv.lookAheadQueueFrames,
					L"F15: lit lookup must apply [vprenderer.motion.Default] (dejudder_strength=0 -> 0 lookahead)");
				Assert::IsTrue(darkAdv.lookAheadQueueFrames > 0u,
					L"F15: matching [vprenderer.motion.Cinema] declared before [vprenderer.motion.Default] must override base");
			}

			// Part 2 (CT-32): DefaultSectionNotAppliedWarning fires only when [vprenderer.Default] exists unapplied
			// in a non-unified config file.
			SettingsTestSupport::ScopedSplitConfigDir nonUnifiedCfg(
				"b2ct32",
				"[vprenderer.Default]\nquality: high\n",
				"");
			ConfigFile nonUnified;
			Assert::IsTrue(nonUnified.Load(nonUnifiedCfg.hostPath, ConfigFile::ReadPolicy::Fresh));

			const std::set<std::string> noneApplied;
			const std::string warn = ::RendererProfileConfig::DefaultSectionNotAppliedWarning(nonUnified, noneApplied);
			Assert::IsFalse(warn.empty(), L"CT-32: unapplied [vprenderer.Default] without [general] must warn");
			Assert::IsTrue(warn.find("[vprenderer.Default]") != std::string::npos,
				L"CT-32: warning must explicitly name [vprenderer.Default]");

			// Negative control: when already in appliedSections, no warning.
			const std::set<std::string> defaultApplied{ ConfigFile::NormalizeName("vprenderer.Default") };
			Assert::IsTrue(::RendererProfileConfig::DefaultSectionNotAppliedWarning(nonUnified, defaultApplied).empty(),
				L"CT-32 negative control: applied [vprenderer.Default] must not warn");

			// Negative control: unified config with [general] must not warn.
			SettingsTestSupport::ScopedSplitConfigDir unifiedCfg(
				"b2ct32u",
				"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nquality: high\n",
				"");
			ConfigFile unified;
			Assert::IsTrue(unified.Load(unifiedCfg.hostPath, ConfigFile::ReadPolicy::Fresh));
			Assert::IsTrue(::RendererProfileConfig::DefaultSectionNotAppliedWarning(unified, noneApplied).empty(),
				L"CT-32 negative control: unified file with [general] must not trigger non-unified warning");
		}

		// F72 / F173: non-low-latency queue profiles preserve the inherited 200-250 ms target_latency_ms
		// even when defining target_frames; only [queue.low_latency] clears it to 0.
		TEST_METHOD(Batch2a_F72_F173_QueueDelayPreservedForNonLowLatencyClearedForLowLatency)
		{
			ScopedLatchReset latchReset;

			SettingsTestSupport::ScopedSplitConfigDir cfg(
				"b2f72",
				"[general]\n"
				"renderer: VP Renderer\n"
				"[queue]\n"
				"queue_size: 4\n"
				"target_frames: 3\n"
				"[queue.SmoothCustom]\n"
				"queue_size: 6\n"
				"target_frames: 4\n"
				"[queue.low_latency]\n"
				"queue_size: 2\n"
				"target_frames: 1\n",
				"");
			const auto baseSnap = BuildQueueSnapshot(cfg);
			ConfigFile hostCfg;
			Assert::IsTrue(hostCfg.Load(cfg.hostPath, ConfigFile::ReadPolicy::Fresh));

			// Base [queue] keeps the inherited standard 200-250 ms delay.
			const auto baseAdv = Vpv::ProfileQueueAdvice::ForSnapshot(*baseSnap);
			Assert::IsTrue(baseAdv.queue.hasTargetLatencyMs,
				L"F72: base [queue] must keep target_latency_ms enabled");
			Assert::IsTrue(baseAdv.queue.targetLatencyMs >= 200 && baseAdv.queue.targetLatencyMs <= 250,
				L"F72: base [queue] must carry standard 200-250 ms delay");

			// Non-low-latency custom queue profile with its own target_frames must KEEP the inherited 200-250 ms delay.
			{
				UnifiedProfileRuntime::Snapshot smoothSnap = *baseSnap;
				smoothSnap.queue.profile = "SmoothCustom";
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(smoothSnap);
				Assert::IsTrue(adv.queue.hasTargetLatencyMs,
					L"F72: non-low-latency queue profile must keep target_latency_ms enabled");
				Assert::IsTrue(adv.queue.targetLatencyMs >= 200 && adv.queue.targetLatencyMs <= 250,
					L"F72: non-low-latency queue profile must preserve inherited 200-250 ms delay");
				const auto direct = Vpv::ProfileQueueAdvice::ResolveQueueExtras(hostCfg, "smoothcustom");
				Assert::IsTrue(direct.hasTargetLatencyMs && direct.targetLatencyMs == adv.queue.targetLatencyMs,
					L"F72: ResolveQueueExtras must agree with ForSnapshot on non-low-latency variant");
			}

			// Negative control / contrast: [queue.low_latency] MUST clear target_latency_ms to 0.
			{
				UnifiedProfileRuntime::Snapshot lowSnap = *baseSnap;
				lowSnap.queue.profile = "low_latency";
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(lowSnap);
				Assert::IsFalse(adv.queue.hasTargetLatencyMs,
					L"F72/F173: [queue.low_latency] must clear hasTargetLatencyMs");
				Assert::AreEqual(0, adv.queue.targetLatencyMs,
					L"F72/F173: [queue.low_latency] must clear targetLatencyMs to 0");
				const auto direct = Vpv::ProfileQueueAdvice::ResolveQueueExtras(hostCfg, "low_latency");
				Assert::IsFalse(direct.hasTargetLatencyMs,
					L"F72/F173: ResolveQueueExtras must agree with ForSnapshot on [queue.low_latency]");
				Assert::AreEqual(0, direct.targetLatencyMs);
			}
		}

		// F106 / F107: shared-key migration works without VP-V-owned keys, LoadEffective stays on
		// vpv.cfg while uncopied VP-V keys exist in host .cfg, and real VideoProcessorVPRenderer.dll
		// visibly replaces Bill lanczos->auto and white_noise->blue_noise in billChoicesReplaced.
		TEST_METHOD(Batch2a_F106_F107_BillOverridesVisibleAndUncopiedVpvKeysWarned)
		{
			// Part A (F106): MigrateFromHostConfig copies shared keys from a plain Bill file.
			{
				SettingsTestSupport::ScopedSplitConfigDir plainBill(
					"b2f106a",
					"[general]\nrenderer: VP Renderer\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n",
					"");
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(plainBill.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigEditorCore::ConfigDocument outDoc;
				Assert::IsTrue(Vpv::SidecarConfig::MigrateFromHostConfig(hostCfg, outDoc),
					L"F106: plain Bill file with shared keys must migrate them to vpv.cfg doc");
				Assert::AreEqual(std::string("lanczos"),
					outDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"));
				Assert::AreEqual(std::string("white_noise"),
					outDoc.Get("vprenderer.scaling.Default", "dithering"));

				// Negative control: pure Bill config with zero VP-V-owned or shared keys returns false.
				SettingsTestSupport::ScopedSplitConfigDir emptyBill(
					"b2f106n",
					"[general]\nfullscreen: false\n",
					"");
				ConfigFile emptyHostCfg;
				Assert::IsTrue(emptyHostCfg.Load(emptyBill.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigEditorCore::ConfigDocument emptyOutDoc;
				Assert::IsFalse(Vpv::SidecarConfig::MigrateFromHostConfig(emptyHostCfg, emptyOutDoc),
					L"F106 negative control: Bill file with no VP-V or shared keys must not migrate");
			}

			// Part B (F107): LoadEffective ignores stale host VP-V keys in favor of vpv.cfg and emits a runtime DebugLog warning.
			{
				ScopedDebugLogCapture logCap;
				SettingsTestSupport::ScopedSplitConfigDir split(
					"b2f107",
					"[general]\nrenderer: VP Renderer\n[vpv]\ndeband_vp: on\nhdr_inference: original\n",
					"[vpv]\ndeband_vp: off\n");
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(split.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile effective;
				bool usedLegacy = true;
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(hostCfg, effective, &usedLegacy, &err),
					L"F107: LoadEffective must succeed when sibling vpv.cfg is valid");
				Assert::IsFalse(usedLegacy, L"F107: valid vpv.cfg must disable legacy fallback");
				std::string val;
				Assert::IsTrue(effective.TryGetString("vpv", "deband_vp", val));
				Assert::AreEqual(std::string("off"), val,
					L"F107: vpv.cfg must remain single source of truth over stale host VP-V key");
				Assert::IsTrue(logCap.Text().find("uncopied VP-V key(s)") != std::string::npos,
					L"F107: LoadEffective must emit runtime DebugLog warning for uncopied VP-V keys in host config");

				// Negative control: clean host config with zero uncopied VP-V keys emits NO uncopied warning.
				logCap.Clear();
				SettingsTestSupport::ScopedSplitConfigDir cleanSplit(
					"b2f107c",
					"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nsdr_target_nits: 100\n",
					"[vprenderer.Default]\ndeband_vp: off\n");
				ConfigFile cleanHostCfg;
				Assert::IsTrue(cleanHostCfg.Load(cleanSplit.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile cleanEffective;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(cleanHostCfg, cleanEffective, &usedLegacy, &err));
				Assert::IsTrue(logCap.Text().find("uncopied VP-V key(s)") == std::string::npos,
					L"F107 negative control: clean host config must not emit uncopied VP-V key warning");
			}

			// Part C (F106 real DLL): VideoProcessorLibplaceboSettingsDumpForTest overrides
			// lanczos->auto and white_noise->blue_noise visibly in billChoicesReplaced on VP-V,
			// while Original pathway keeps Bill's choices untouched (negative control).
			{
				const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
					SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
				HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
				Assert::IsNotNull(dll, L"Build VideoProcessorVPRenderer.dll before this test");
				using DumpExport = int(__cdecl*)(const char*, char*, int);
				const auto dumpFn = reinterpret_cast<DumpExport>(
					GetProcAddress(dll, "VideoProcessorLibplaceboSettingsDumpForTest"));
				Assert::IsNotNull(reinterpret_cast<void*>(dumpFn), L"SettingsDumpForTest export present");

				auto runDump = [&](const char* tag, const std::string& hostText, const std::string& vpvText) -> std::string {
					SettingsTestSupport::ScopedSplitConfigDir cfg(tag, hostText, vpvText);
					std::vector<char> buf(1u << 20, '\0');
					const int n = dumpFn(cfg.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
					Assert::IsTrue(n > 0, L"SettingsDumpForTest returned settings dump");
					std::string out(buf.data());
					out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
					return out;
				};

				const std::string billHost =
					"[general]\npersist_profile_selection: false\n"
					"[vprenderer.Default]\nquality: high\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n";

				// Negative control: Original pathway keeps lanczos & white_noise untouched with empty billChoicesReplaced.
				const std::string origDump = runDump("b2f106o", billHost, "[vpv]\npipeline_original_pathway: on\n");
				Assert::AreEqual(std::string("lanczos"),
					SettingsTestSupport::DescribeValue(origDump, "chromaUpscaler"));
				Assert::AreEqual(std::string("white_noise"),
					SettingsTestSupport::DescribeValue(origDump, "dithering"));
				Assert::IsTrue(SettingsTestSupport::DescribeValue(origDump, "billChoicesReplaced").empty(),
					L"F106 negative control: Original pathway must not replace Bill choices");

				// Positive path: VP-V pathway replaces Bill-inherited lanczos->auto & white_noise->blue_noise visibly.
				const std::string vpvDump = runDump("b2f106v", billHost, "[vpv]\npipeline_original_pathway: off\n");
				Assert::AreEqual(std::string("auto"),
					SettingsTestSupport::DescribeValue(vpvDump, "chromaUpscaler"),
					L"F106: VP-V must override Bill-inherited lanczos -> auto");
				Assert::AreEqual(std::string("blue_noise"),
					SettingsTestSupport::DescribeValue(vpvDump, "dithering"),
					L"F106: VP-V must override Bill-inherited white_noise -> blue_noise");
				const std::string replaced = SettingsTestSupport::DescribeValue(vpvDump, "billChoicesReplaced");
				Assert::IsFalse(replaced.empty(), L"F106: billChoicesReplaced must be non-empty when Bill values are overridden");
				Assert::IsTrue(replaced.find(FallbackCatalog::BillChoiceReplacedText("lanczos", "auto")) != std::string::npos,
					L"F106: billChoicesReplaced must record lanczos -> auto");
				Assert::IsTrue(replaced.find(FallbackCatalog::BillChoiceReplacedText("white_noise", "blue_noise")) != std::string::npos,
					L"F106: billChoicesReplaced must record white_noise -> blue_noise");

				// F106 audit fix (9ffc5833f): explicit user choices in vpv.cfg must be PRESERVED (never overridden).
				const std::string explicitVpvDump = runDump(
					"b2f106e",
					billHost,
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: ordered_fixed\n");
				Assert::AreEqual(std::string("lanczos"),
					SettingsTestSupport::DescribeValue(explicitVpvDump, "chromaUpscaler"),
					L"F106: explicit vpv.cfg chroma_upscaler: lanczos must be preserved");
				Assert::AreEqual(std::string("ordered_fixed"),
					SettingsTestSupport::DescribeValue(explicitVpvDump, "dithering"),
					L"F106: explicit vpv.cfg dithering: ordered_fixed must be preserved");
			}
		}

		// F44 / F118 / F54 / F161 / F11 / F141 / F12 / F179 engine defaults and policy contracts.
		TEST_METHOD(Batch2a_F44_F118_F54_F161_F11_F141_F12_F179_EngineDefaultsAndPolicies)
		{
			// F44: LaneAheadPolicy auto defaults OFF; explicit On remains enabled.
			Assert::IsFalse(VpMotion::LaneAhead::kAutoAccepted, L"F44: kAutoAccepted must default false");
			Assert::IsFalse(VpMotion::LaneAhead::KeyOn(VpMotion::LaneAhead::SpareKey::Auto,
				VpMotion::LaneAhead::kAutoAccepted), L"F44: Auto must resolve off");
			Assert::IsTrue(VpMotion::LaneAhead::KeyOn(VpMotion::LaneAhead::SpareKey::On,
				VpMotion::LaneAhead::kAutoAccepted), L"F44 negative control: explicit On must resolve on");

			// F118: AdaptiveDownscale default wBase == 0.2f (not legacy 1.0f).
			const AdaptiveDownscale::Settings adDefaults{};
			Assert::AreEqual(0.2f, adDefaults.wBase, 1e-6f, L"F118: AdaptiveDownscale default wBase must be 0.2f");

			// F54: DebandYield detects HDR (PQ/HLG) and refuses to yield on HDR; FallbackCatalog engages "vp deband".
			Assert::IsTrue(Vpv::DebandYield::IsHdrTransfer(PL_COLOR_TRC_PQ));
			Assert::IsTrue(Vpv::DebandYield::IsHdrTransfer(PL_COLOR_TRC_HLG));
			Assert::IsFalse(Vpv::DebandYield::IsHdrTransfer(PL_COLOR_TRC_BT_1886));
			Assert::IsFalse(Vpv::DebandYield::IsHdrTransfer(PL_COLOR_TRC_SRGB));

			Vpv::DebandYield::BillDebandSnapshot eligibleBill{};
			eligibleBill.eligible = true;
			eligibleBill.on = true;
			Assert::IsTrue(Vpv::DebandYield::Decide(eligibleBill, true, "on", true, false, false),
				L"F54 negative control: SDR source should still yield to VP deband");
			Assert::IsFalse(Vpv::DebandYield::Decide(eligibleBill, true, "on", true, false, true),
				L"F54: HDR PQ/HLG source must NOT yield to VP deband");

			const auto hdrFb = FallbackCatalog::VpDeband(true, false, true, false, false, "", true);
			Assert::IsTrue(hdrFb.engaged, L"F54: HDR source with VP deband active must engage visible fallback");
			Assert::AreEqual(std::string("vp deband"), hdrFb.id);
			const auto sdrFb = FallbackCatalog::VpDeband(true, false, true, false, false, "", false);
			Assert::IsFalse(sdrFb.engaged, L"F54 negative control: SDR non-failed VP deband must stay released");

			// F161: TdV2 NoSplitFineBandUntouched statusText names BOTH fine band untouched AND low/middle still averaged.
			const std::string tdNote = TdV2::MetaOf(TdV2::StandInKind::NoSplitFineBandUntouched).statusText;
			Assert::IsTrue(tdNote.find("fine band untouched") != std::string::npos,
				L"F161: statusText must state fine band untouched");
			Assert::IsTrue(tdNote.find("low and middle bands are still averaged") != std::string::npos,
				L"F161: statusText must also disclose low and middle bands are still averaged");

			// F11 / F141: SourceRateHz returns locked film rate when known, falling back to capture/display rate.
			Assert::AreEqual(23.976, Vpv::MotionHost::SourceRateHz(23.976, 59.94), 1e-6,
				L"F11/F141: 24-in-60 pulldown must budget at film rate 23.976 Hz");
			Assert::AreEqual(59.94, Vpv::MotionHost::SourceRateHz(0.0, 59.94), 1e-6,
				L"F11/F141 negative control: absent film rate falls back to display/capture rate");

			// F179: RenderAhead::Presenter exposes preCreditQueueTarget independent of activeQueueTarget.
			RenderAhead::Presenter presenter;
			Assert::AreEqual<size_t>(0u, presenter.preCreditQueueTarget.load());
			presenter.activeQueueTarget.store(3u);
			presenter.preCreditQueueTarget.store(5u);
			Assert::AreEqual<size_t>(3u, presenter.activeQueueTarget.load());
			Assert::AreEqual<size_t>(5u, presenter.preCreditQueueTarget.load());

			// F12 / F179: FallbackCatalog::AllIds() and FallbackPlainText cover new IDs.
			const std::vector<std::string> allIds = FallbackCatalog::AllIds();
			for (const char* id : { "hiccup repair", "de-judder", "skeleton tap ring" })
			{
				Assert::IsTrue(ContainsId(allIds, id),
					(std::wstring(L"F12/F179: FallbackCatalog::AllIds missing ") + std::wstring(id, id + std::strlen(id))).c_str());
				const char* sentence = FallbackPlainText::Sentence(id);
				Assert::IsTrue(sentence != nullptr && sentence[0] != '\0',
					(std::wstring(L"F12/F179: FallbackPlainText missing ") + std::wstring(id, id + std::strlen(id))).c_str());
			}
			Assert::IsTrue(FallbackCatalog::HiccupRepairUnavailable(true).engaged);
			Assert::IsFalse(FallbackCatalog::HiccupRepairUnavailable(false).engaged);
			Assert::IsTrue(FallbackCatalog::DejudderUnavailable(true).engaged);
			Assert::IsFalse(FallbackCatalog::DejudderUnavailable(false).engaged);
		}

		// F77 / F125: libplacebo-388 opt-in switches default false (Bill exact 64..940/960 on 10-bit limited),
		// preserve BTB/WTW codes 40 and 980 (4..1019) when enabled, and restore Bill limits cleanly when reset.
		TEST_METHOD(Batch2a_F77_F125_Libplacebo388GatedBtbWtwAndDarkScenePeakClamp)
		{
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH) && defined(PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH)
			struct SwitchRestoreGuard
			{
				bool btb;
				bool clamp;
				~SwitchRestoreGuard()
				{
					pl_vpv_set_limited_range_btb_wtw(btb);
					pl_vpv_set_dark_scene_peak_clamp(clamp);
				}
			} guard{ pl_vpv_get_limited_range_btb_wtw(), pl_vpv_get_dark_scene_peak_clamp() };

			Assert::IsFalse(pl_vpv_get_limited_range_btb_wtw(),
				L"F77: limited-range BTB/WTW switch must default false");
			Assert::IsFalse(pl_vpv_get_dark_scene_peak_clamp(),
				L"F125: dark-scene peak clamp switch must default false");

			pl_color_repr r10{};
			r10.levels = PL_COLOR_LEVELS_LIMITED;
			r10.bits.color_depth = 10;
			r10.bits.sample_depth = 16;
			r10.bits.bit_shift = 0;

			const float kCode40 = 40.0f / 65535.0f;
			const float kCode64 = 64.0f / 65535.0f;
			const float kCode940 = 940.0f / 65535.0f;
			const float kCode960 = 960.0f / 65535.0f;
			const float kCode980 = 980.0f / 65535.0f;
			const float kCode4 = 4.0f / 65535.0f;
			const float kCode1019 = 1019.0f / 65535.0f;

			// Default OFF (Bill exact 64..940 / 64..960) + negative control proving hazard (40 & 980 clipped).
			float lo[4] = {}, hi[4] = {};
			pl_color_repr_limits(&r10, lo, hi);
			Assert::AreEqual(kCode64, lo[0], 1e-6f);
			Assert::AreEqual(kCode940, hi[0], 1e-6f);
			Assert::AreEqual(kCode64, lo[1], 1e-6f);
			Assert::AreEqual(kCode960, hi[1], 1e-6f);
			Assert::IsTrue(kCode40 < lo[0], L"F77 negative control: default limits clip BTB code 40");
			Assert::IsTrue(kCode980 > hi[0] && kCode980 > hi[1],
				L"F77 negative control: default limits clip WTW code 980");

			// Enabled ON -> legal 10-bit BTB/WTW range 4..1019 preserves codes 40 and 980.
			pl_vpv_set_limited_range_btb_wtw(true);
			Assert::IsTrue(pl_vpv_get_limited_range_btb_wtw());
			pl_color_repr_limits(&r10, lo, hi);
			for (int c = 0; c < 3; ++c)
			{
				Assert::AreEqual(kCode4, lo[c], 1e-6f);
				Assert::AreEqual(kCode1019, hi[c], 1e-6f);
				Assert::IsTrue(kCode40 >= lo[c], L"F77: enabled limits must preserve BTB code 40");
				Assert::IsTrue(kCode980 <= hi[c], L"F77: enabled limits must preserve WTW code 980");
			}

			// Reset OFF -> restores Bill exact 64..940 / 64..960 cleanly.
			pl_vpv_set_limited_range_btb_wtw(false);
			Assert::IsFalse(pl_vpv_get_limited_range_btb_wtw());
			pl_color_repr_limits(&r10, lo, hi);
			Assert::AreEqual(kCode64, lo[0], 1e-6f);
			Assert::AreEqual(kCode940, hi[0], 1e-6f);
			Assert::AreEqual(kCode64, lo[1], 1e-6f);
			Assert::AreEqual(kCode960, hi[1], 1e-6f);

			// F125 switch round-trip.
			pl_vpv_set_dark_scene_peak_clamp(true);
			Assert::IsTrue(pl_vpv_get_dark_scene_peak_clamp());
			pl_vpv_set_dark_scene_peak_clamp(false);
			Assert::IsFalse(pl_vpv_get_dark_scene_peak_clamp());
#else
			Assert::Fail(L"F77/F125: PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH and PL_VPV_DARK_SCENE_PEAK_CLAMP_SWITCH must be defined by libplacebo-vpv colorspace.h");
#endif
		}

		// B13: OutputSegments::AppendDebugOutputStampHook is a no-op when VP_DEBUG_OUTPUT_STAMP is unset,
		// and when set parses, updates stamp_hi/stamp_lo without duplication, orders at DebugStamp (rank 500),
		// and cleans up cleanly via DestroyDebugOutputStampHook on a WARP pl_gpu.
		BEGIN_TEST_METHOD_ATTRIBUTE(Batch2a_B13_DebugOutputStampHookGatedAndOrdered)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch2a_B13_DebugOutputStampHookGatedAndOrdered)
		{
			ScopedEnvVar env("VP_DEBUG_OUTPUT_STAMP");

			pl_hook dummyOutputStage{};
			std::vector<const pl_hook*> frameHooks{ &dummyOutputStage };
			const pl_hook* cachedHook = nullptr;
			pl_gpu cachedGpu = nullptr;
			uint64_t cachedWord = 0;
			bool cachedValid = false;

			// Negative control: unset env var -> strictly no-op even with null or valid GPU.
			env.Set("");
			Assert::IsFalse(VpFrameStamp::OutputStampEnabled(),
				L"B13 negative control: OutputStampEnabled must be false when VP_DEBUG_OUTPUT_STAMP is unset");
			OutputSegments::AppendDebugOutputStampHook(
				frameHooks, nullptr, cachedHook, cachedGpu, cachedWord, cachedValid, 42u, 3u);
			Assert::AreEqual<size_t>(1u, frameHooks.size());
			Assert::IsNull(cachedHook);
			Assert::IsFalse(cachedValid);

			// Create WARP pl_d3d11 device.
			pl_log_params logParams{};
			logParams.log_level = PL_LOG_WARN;
			pl_log log = pl_log_create(PL_API_VER, &logParams);
			std::string adapterName;
			const pl_d3d11_params devParams = ExtendedRangeGpuProbe::TestDeviceParams(&adapterName);
			pl_d3d11 d3d = pl_d3d11_create(log, &devParams);
			struct GpuGuard
			{
				pl_log l;
				pl_d3d11 d;
				const pl_hook*& h;
				pl_gpu& g;
				uint64_t& w;
				bool& v;
				~GpuGuard()
				{
					OutputSegments::DestroyDebugOutputStampHook(h, g, w, v);
					pl_d3d11_destroy(&d);
					pl_log_destroy(&l);
				}
			} gpuGuard{ log, d3d, cachedHook, cachedGpu, cachedWord, cachedValid };
			Assert::IsNotNull(d3d, L"B13: failed to create WARP pl_d3d11 device");

			// Negative control with real GPU still disabled.
			OutputSegments::AppendDebugOutputStampHook(
				frameHooks, d3d->gpu, cachedHook, cachedGpu, cachedWord, cachedValid, 42u, 3u);
			Assert::AreEqual<size_t>(1u, frameHooks.size());
			Assert::IsNull(cachedHook);

			// Enable VP_DEBUG_OUTPUT_STAMP=1 -> parses, updates dynamic word, appends strictly after OutputStage.
			env.Set("1");
			Assert::IsTrue(VpFrameStamp::OutputStampEnabled());
			const uint64_t word1 = VpFrameStamp::Word(VpFrameStamp::kKindOutput, static_cast<int>(42u & 63u), 3u);
			OutputSegments::AppendDebugOutputStampHook(
				frameHooks, d3d->gpu, cachedHook, cachedGpu, cachedWord, cachedValid, 42u, 3u);
			Assert::IsNotNull(cachedHook, L"B13: debug output stamp shader must parse cleanly");
			Assert::IsTrue(cachedValid, L"B13: debug output stamp must bind stamp_hi/stamp_lo dynamic params");
			Assert::AreEqual(word1, cachedWord);
			Assert::AreEqual<size_t>(2u, frameHooks.size(), L"B13: stamp hook must be appended once");
			Assert::IsTrue(frameHooks[0] == &dummyOutputStage, L"B13: existing OutputStage hook stays before stamp");
			Assert::IsTrue(frameHooks[1] == cachedHook, L"B13: DebugStamp (rank 500) must sit after OutputStage");

			// Second call with new sequence/index updates word in place without duplicating hook.
			const uint64_t word2 = VpFrameStamp::Word(VpFrameStamp::kKindOutput, static_cast<int>(43u & 63u), 5u);
			OutputSegments::AppendDebugOutputStampHook(
				frameHooks, d3d->gpu, cachedHook, cachedGpu, cachedWord, cachedValid, 43u, 5u);
			Assert::AreEqual(word2, cachedWord);
			Assert::AreEqual<size_t>(2u, frameHooks.size(), L"B13: updating stamp must not duplicate hook");

			// Clean teardown resets cached hook, gpu, word, and valid flag.
			OutputSegments::DestroyDebugOutputStampHook(cachedHook, cachedGpu, cachedWord, cachedValid);
			Assert::IsNull(cachedHook);
			Assert::IsNull(cachedGpu);
			Assert::AreEqual<uint64_t>(0u, cachedWord);
			Assert::IsFalse(cachedValid);
		}

		// Batch 1b Re-Audit Must-Fix #1 & S2: real VideoProcessorVPRenderer.dll live reload refusal
		// retains last-accepted picture settings, light-drive settings, AND the last-accepted copy's
		// OWN pathway (VP-V stays VP-V; Original stays Original and never flips into VP-V).
		TEST_METHOD(Batch2a_ReAudit1b_MustFix1_S2_RealRendererLiveReloadRetainsSettingsAndPathway)
		{
			ScopedLatchReset latchReset;

			struct NoopRendererCallback final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override {}
			};

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE plugin = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ plugin };
			Assert::IsNotNull(plugin, L"Build VideoProcessorVPRenderer.dll before this test");

			std::string attachReason;
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(plugin, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());

			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(plugin, VP_LIBPLACEBO_DESTROY_EXPORT));
			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(plugin, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsTrue(createFn != nullptr && destroyFn != nullptr && dumpFn != nullptr,
				L"renderer DLL must export Create, Destroy, and SettingsDumpForTest");

			auto dumpSettings = [&](const std::string& hostPath) -> std::string {
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, L"SettingsDumpForTest must succeed");
				std::string out(buf.data());
				out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
				return out;
			};

			struct RendGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RendGuard() { if (r && destroy) destroy(r); }
			};

			auto loadSnap = [](const std::string& hostPath) -> std::shared_ptr<const UnifiedProfileRuntime::Snapshot> {
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(hostPath, ConfigFile::ReadPolicy::Fresh));
				UnifiedProfileRuntime::Runtime rt;
				std::string err;
				Assert::IsTrue(rt.Initialize(cfg, {}, err), std::wstring(err.begin(), err.end()).c_str());
				const auto snap = rt.GetSnapshot();
				Assert::IsTrue(static_cast<bool>(snap));
				return snap;
			};

			auto makeState = [](EOTF eotf, ColorSpace cs) -> VideoStateComPtr {
				VideoStateComPtr st = new VideoState();
				st->valid = true;
				st->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
				st->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				st->eotf = eotf;
				st->colorspace = cs;
				return st;
			};

			const std::string billHost =
				"[general]\npersist_profile_selection: false\n"
				"[vprenderer.Default]\nquality: high\n"
				"[queue.Normal]\ntarget_frames: 3\n";
			const std::string goodVpvBody =
				"[vprenderer.Default]\ndeband_vp: on\n"
				"[led_drive.Default]\nenabled: true\ncommand_source: compensate\ngamma_boost: 2.3\nknee: 0.11\n"
				"[projector.Default]\nprotocol: barco_ascii\nport: COM1\n";
			const std::string damagedVpv =
				"[vpv]\npipeline_original_pathway: off\n"
				"[vprenderer.Default]\ndeband_vp: NOT_A_BOOL\n"
				"stray_corrupt_line_without_separator\n";

			NoopRendererCallback callback;

			// Case A: Starting in VP-V -> damage vpv.cfg -> live reload + in-place source change keeps VP-V +
			// real picture settings (debandVp=on) + light-drive settings (gammaBoost=2.3, knee=0.11).
			{
				SettingsTestSupport::ScopedSplitConfigDir cfg(
					"b2mf1v", billHost, "[vpv]\npipeline_original_pathway: off\n" + goodVpvBody);
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				RendGuard rend{ createFn(&callback, 101, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(rend.r);
				auto* ledExt = Vpv::Query<Vpv::IVpvLed>(rend.r);
				auto* statusExt = Vpv::Query<Vpv::IVpvStatus>(rend.r);
				Assert::IsTrue(ledExt != nullptr && statusExt != nullptr);

				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::SDR, ColorSpace::REC_709)));
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));

				const std::string beforeDump = dumpSettings(cfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(beforeDump, "pipelineOriginalPathway"));
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(beforeDump, "debandVp"));

				auto projector = std::make_shared<FakeProjector>();
				std::mutex driveMtx;
				LedDrive::DynamicDriveHost driveHost(driveMtx);
				driveHost.SetPortFactoryForTest([projector] { return std::make_unique<FakePort>(projector); });
				auto loadCfg = [&]() -> std::shared_ptr<ConfigFile> {
					auto c = std::make_shared<ConfigFile>();
					Assert::IsTrue(c->Load(cfg.hostPath, ConfigFile::ReadPolicy::Fresh));
					return c;
				};
				driveHost.ApplySnapshot(loadCfg(), "file", LedDrive::HostContext());
				Assert::AreEqual(2.3, driveHost.Params().gammaBoost, 1e-12);
				Assert::AreEqual(0.11, driveHost.Params().knee, 1e-12);

				// Damage vpv.cfg and trigger live reload + in-place source change (SDR/REC_709 -> HDR10/REC_2020, same 1920x1080).
				WriteBytesW(Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(cfg.vpvPath), damagedVpv);
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));
				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::PQ, ColorSpace::BT_2020)),
					L"S2: in-place SDR->HDR10 source change must return true");
				driveHost.ApplySnapshot(loadCfg(), "file", LedDrive::HostContext());

				const std::string afterDump = dumpSettings(cfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(afterDump, "pipelineOriginalPathway"),
					L"Must-Fix #1/S2: VP-V refused live reload must stay on VP-V");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(afterDump, "debandVp"),
					L"S2: real picture setting debandVp must survive damaged live reload");
				Assert::IsFalse(SettingsTestSupport::DescribeValue(afterDump, "pipelineSettingsProblems").empty(),
					L"Must-Fix #1/S2: refused live reload must surface visible pipelineSettingsProblems");
				Assert::AreEqual(2.3, driveHost.Params().gammaBoost, 1e-12,
					L"S2: light-drive gamma_boost must survive damaged live reload");
				Assert::AreEqual(0.11, driveHost.Params().knee, 1e-12,
					L"S2: light-drive knee must survive damaged live reload");
			}

			// Case B: Starting in Original (with enabled: true led_drive that VP-V WOULD activate!) ->
			// damage vpv.cfg (containing pipeline_original_pathway: off) -> live reload + in-place source change
			// MUST retain Original pathway (never flip into VP-V!).
			{
				SettingsTestSupport::ScopedSplitConfigDir cfg(
					"b2mf1o", billHost, "[vpv]\npipeline_original_pathway: on\n" + goodVpvBody);
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				RendGuard rend{ createFn(&callback, 102, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(rend.r);
				auto* ledExt = Vpv::Query<Vpv::IVpvLed>(rend.r);
				Assert::IsNotNull(ledExt);

				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::SDR, ColorSpace::REC_709)));
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));
				Vpv::StringSink ledBefore;
				Assert::IsTrue(ledExt->Status(ledBefore));
				Assert::AreEqual(std::string("off"), ledBefore.text,
					L"Must-Fix #1 precondition: Original pathway keeps Dynamic Drive off even with enabled: true");

				// Damage vpv.cfg with pipeline_original_pathway: off + syntax corruption.
				WriteBytesW(Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(cfg.vpvPath), damagedVpv);
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));
				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::PQ, ColorSpace::BT_2020)),
					L"Must-Fix #1: in-place SDR->HDR10 source change must return true");

				Vpv::StringSink ledAfter;
				Assert::IsTrue(ledExt->Status(ledAfter));
				Assert::AreEqual(std::string("off"), ledAfter.text,
					L"Must-Fix #1: refused live reload while in Original MUST keep Original pathway (never flip into VP-V)");
			}
		}

		// Batch 1b Re-Audit Must-Fix #2: ValidateAndCleanVpvConfigForRuntime collects ALL issues in one pass,
		// removes bad keys / paired-group violations / bad-'when' profiles / unknown sections from cleanedOut,
		// keeps valid keys intact, and formats every issue visibly.
		TEST_METHOD(Batch2a_ReAudit1b_MustFix2_ValidateAndCleanOnePassRemovesBadGroupsAndReportsAll)
		{
			// Negative control: clean config passes with zero issues (deband_vp belongs under [vprenderer.Default]).
			{
				SettingsTestSupport::ScopedSplitConfigDir cleanCfg(
					"b2mf2ok",
					"[general]\nrenderer: VP Renderer\n",
					"[vprenderer.Default]\ndeband_vp: on\n"
					"[led_drive.Default]\nenabled: false\nled_floor: 80\nled_ceiling: 200\n");
				ConfigFile raw;
				Assert::IsTrue(raw.Load(cleanCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile cleaned;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(raw, cleaned, issues));
				Assert::IsTrue(issues.empty(), L"Must-Fix #2 negative control: clean config has zero issues");
				std::string v;
				Assert::IsTrue(cleaned.TryGetString("vprenderer.default", "deband_vp", v) && v == "on");
			}

			// Multi-fault config: valid key + unknown key + bad value + floor>ceiling group +
			// two-devices-on-one-port group + bad when profile + unknown section.
			{
				SettingsTestSupport::ScopedSplitConfigDir badCfg(
					"b2mf2bad",
					"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nsdr_target_nits: 100\n[queue.Normal]\ntarget_frames: 3\n",
					"[vpv]\n"
					"pipeline_original_pathway: MAYBE_BAD\n"
					"no_such_vpv_key: 123\n"
					"[vprenderer.Default]\n"
					"deband_vp: on\n"
					"[queue.Normal]\n"
					"target_latency_ms: 210\n"
					"[ambient]\n"
					"mode: sensor\n"
					"port: COM4\n"
					"[projector.Default]\n"
					"protocol: barco_ascii\n"
					"port: COM4\n"
					"[led_drive.Default]\n"
					"enabled: false\n"
					"led_floor: 220\n"
					"led_ceiling: 150\n"
					"[vprenderer.badwhen]\n"
					"when: $$$INVALID$$$\n"
					"dejudder_strength: 0.5\n"
					"[bogus_section]\n"
					"foo: bar\n");
				ConfigFile raw;
				Assert::IsTrue(raw.Load(badCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile cleaned;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				const bool ok = Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(raw, cleaned, issues);
				Assert::IsFalse(ok, L"Must-Fix #2: non-warning validation errors must return false");

				// Valid key survives.
				std::string kept;
				Assert::IsTrue(cleaned.TryGetString("vprenderer.default", "deband_vp", kept) && kept == "on",
					L"Must-Fix #2: valid deband_vp key must survive cleaning");

				// Bad key, unknown key, violating floor/ceiling group, colliding port group, bad-when profile, unknown section all REMOVED.
				std::string dropped;
				Assert::IsFalse(cleaned.TryGetString("vpv", "pipeline_original_pathway", dropped),
					L"Must-Fix #2: bad key must be removed from cleanedOut");
				Assert::IsFalse(cleaned.TryGetString("vpv", "no_such_vpv_key", dropped),
					L"Must-Fix #2: unknown key must be removed from cleanedOut");
				Assert::IsFalse(cleaned.TryGetString("led_drive.default", "led_floor", dropped),
					L"Must-Fix #2: violating led_floor must be dropped to default");
				Assert::IsFalse(cleaned.TryGetString("led_drive.default", "led_ceiling", dropped),
					L"Must-Fix #2: violating led_ceiling must be dropped to default");
				Assert::IsFalse(cleaned.TryGetString("ambient", "port", dropped),
					L"Must-Fix #2: colliding ambient.port group must be dropped to defaults");
				Assert::IsFalse(cleaned.HasSection("vprenderer.badwhen"),
					L"Must-Fix #2: profile with bad when: expression must be skipped");
				Assert::IsFalse(cleaned.HasSection("bogus_section"),
					L"Must-Fix #2: unknown section must be removed");

				// Single-pass formatted summary names ALL issues visibly.
				const std::string formatted = Vpv::SidecarConfig::FormatRuntimeConfigIssues(issues);
				Assert::IsTrue(formatted.find("pipeline_original_pathway") != std::string::npos,
					L"Must-Fix #2: formatted summary must name bad key");
				Assert::IsTrue(formatted.find("no_such_vpv_key") != std::string::npos,
					L"Must-Fix #2: formatted summary must name unknown key");
				Assert::IsTrue(formatted.find("led_floor") != std::string::npos &&
					formatted.find("led_ceiling") != std::string::npos,
					L"Must-Fix #2: formatted summary must name floor/ceiling group");
				Assert::IsTrue(formatted.find("ambient.port") != std::string::npos ||
					formatted.find("COM4") != std::string::npos,
					L"Must-Fix #2: formatted summary must name two-devices-on-one-port collision");
				Assert::IsTrue(formatted.find("badwhen") != std::string::npos ||
					formatted.find("when") != std::string::npos,
					L"Must-Fix #2: formatted summary must name bad when profile");
				Assert::IsTrue(formatted.find("bogus_section") != std::string::npos,
					L"Must-Fix #2: formatted summary must name unknown section");

				// Verify shared cleaned startup copy is seen identically by ProfileQueueAdvice & DynamicDriveHost.
				Vpv::SidecarConfig::StoreAcceptedRuntimeConfig(badCfg.hostPath, cleaned, false);
				ConfigFile loadedBack;
				bool usedLegacy = true;
				Assert::IsTrue(Vpv::SidecarConfig::TryLoadAcceptedRuntimeConfig(badCfg.hostPath, loadedBack, &usedLegacy));
				Assert::IsFalse(usedLegacy);
				std::string keptBack;
				Assert::IsTrue(loadedBack.TryGetString("vprenderer.default", "deband_vp", keptBack) && keptBack == "on");

				ScopedLatchReset latchReset;
				const auto snap = BuildQueueSnapshot(badCfg);
				const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*snap, nullptr, &loadedBack, false);
				Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 210,
					L"Must-Fix #2: ProfileQueueAdvice must read the valid key from the cleaned startup copy");

				std::mutex driveMtx;
				LedDrive::DynamicDriveHost driveHost(driveMtx);
				auto hostCfg = std::make_shared<ConfigFile>();
				Assert::IsTrue(hostCfg->Load(badCfg.hostPath, ConfigFile::ReadPolicy::Fresh));
				driveHost.ApplySnapshot(hostCfg, "file", LedDrive::HostContext());
				Assert::IsTrue(driveHost.Rejection().empty(),
					L"Must-Fix #2: DynamicDriveHost must accept cleaned startup copy without rejecting floor/ceiling group");
			}
		}

		// Batch 1b Re-Audit Must-Fix #3: unknown/retired keys in [led_drive], [projector], and [calibration]
		// WARN and continue (return true) instead of refusing the whole config file.
		TEST_METHOD(Batch2a_ReAudit1b_MustFix3_LightAndCalibrationUnknownAndRetiredKeysWarnAndContinue)
		{
			// LedDrive::ValidateForRuntime: unknown + retired keys warn and return true.
			{
				SettingsTestSupport::ScopedSplitConfigDir cfg(
					"b2mf3l",
					"[general]\nrenderer: VP Renderer\n",
					"[led_drive.Default]\nenabled: false\nled_response_ms: 42\nlead_ms: 8\nfuture_unknown_led: yes\n"
					"[projector.Default]\nprotocol: none\nfuture_unknown_proj: 1\n");
				ConfigFile c;
				Assert::IsTrue(c.Load(cfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				std::vector<std::string> warnings;
				std::string err;
				Assert::IsTrue(LedDrive::ValidateForRuntime(c, warnings, err),
					L"Must-Fix #3: unknown/retired keys in led_drive/projector must warn and return true");
				Assert::IsTrue(warnings.size() >= 3u,
					L"Must-Fix #3: expected warnings for led_response_ms, lead_ms, and unknown keys");

				// Negative control: genuinely invalid value still returns false.
				SettingsTestSupport::ScopedSplitConfigDir badValCfg(
					"b2mf3lb",
					"[general]\nrenderer: VP Renderer\n",
					"[led_drive.Default]\nenabled: false\nled_ceiling: 9999\n");
				ConfigFile bc;
				Assert::IsTrue(bc.Load(badValCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				warnings.clear();
				err.clear();
				Assert::IsFalse(LedDrive::ValidateForRuntime(bc, warnings, err),
					L"Must-Fix #3 negative control: invalid led_ceiling must still fail validation");
			}

			// Calibration::ValidateConfigForRuntime: unknown key warns and returns true.
			{
				SettingsTestSupport::ScopedSplitConfigDir cfg(
					"b2mf3c",
					"[general]\nrenderer: VP Renderer\n",
					"[calibration]\nfuture_unknown_cal_key: hello\n");
				ConfigFile c;
				Assert::IsTrue(c.Load(cfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				std::vector<std::string> warnings;
				std::string err;
				Assert::IsTrue(Calibration::ValidateConfigForRuntime(c, warnings, err),
					L"Must-Fix #3: unknown key in [calibration] must warn and return true");
				Assert::IsFalse(warnings.empty(), L"Must-Fix #3: unknown calibration key must emit warning");

				// Negative control: invalid calibration value still returns false.
				SettingsTestSupport::ScopedSplitConfigDir badCal(
					"b2mf3cb",
					"[general]\nrenderer: VP Renderer\n",
					"[calibration]\npatch_window_percent: 999\n");
				ConfigFile bc;
				Assert::IsTrue(bc.Load(badCal.vpvPath, ConfigFile::ReadPolicy::Fresh));
				warnings.clear();
				err.clear();
				Assert::IsFalse(Calibration::ValidateConfigForRuntime(bc, warnings, err),
					L"Must-Fix #3 negative control: out-of-range calibration value must still fail");
			}

			// Combined ValidateAndCleanVpvConfigForRuntime returns true (warnings only, file accepted).
			{
				SettingsTestSupport::ScopedSplitConfigDir combinedCfg(
					"b2mf3a",
					"[general]\nrenderer: VP Renderer\n",
					"[vpv]\ndeband_vp: on\n"
					"[led_drive.Default]\nenabled: false\nled_response_ms: 42\nlead_ms: 8\nfuture_unknown_led: yes\n"
					"[projector.Default]\nprotocol: none\nfuture_unknown_proj: 1\n"
					"[calibration]\nfuture_unknown_cal_key: hello\n");
				ConfigFile raw;
				Assert::IsTrue(raw.Load(combinedCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile cleaned;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(raw, cleaned, issues),
					L"Must-Fix #3: unknown/retired keys across led_drive/projector/calibration must not refuse file");
				Assert::IsFalse(issues.empty());
				for (const auto& issue : issues)
					Assert::IsTrue(issue.isWarningOnly, L"Must-Fix #3: all issues must be warnings only");
			}
		}

		// Batch 1b Re-Audit S1: StepRendererFailureRetryTick backoff (2/5/10/30s up to 10 tries),
		// clear on Original pathway, and clear on sustained rendering.
		TEST_METHOD(Batch2a_ReAudit1b_S1_RendererFailureRetryTickBackoffAndClears)
		{
			const uint32_t kExpectedDelaysMs[] = { 2000u, 5000u, 10000u, 30000u, 30000u, 30000u, 30000u, 30000u, 30000u, 30000u };
			VpvGuiRetry::RetryDecisionState st;
			st.keepFullscreenAndAutoRetry = true;
			uint64_t now = 10000u;

			for (uint32_t i = 0; i < 10u; ++i)
			{
				VpvGuiRetry::RetryTickInput failIn;
				failIn.originalPathway = false;
				failIn.rendererFailed = true;
				failIn.captureReady = true;
				failIn.nowTick = now;
				const auto sched = VpvGuiRetry::StepRendererFailureRetryTick(st, failIn);
				Assert::IsTrue(sched.failureHandled);
				Assert::IsTrue(sched.failure.action == VpvGuiRetry::FailureEventAction::ScheduleRetry);
				Assert::AreEqual(kExpectedDelaysMs[i], sched.failure.delayMs,
					L"S1: backoff must follow 2/5/10/30s schedule");

				now += kExpectedDelaysMs[i];
				failIn.nowTick = now;
				const auto fire = VpvGuiRetry::StepRendererFailureRetryTick(st, failIn);
				Assert::IsTrue(fire.poll.triggerRestart, L"S1: retry must trigger once delay elapses");
				Assert::AreEqual(i + 1u, fire.poll.attemptNumber);
			}

			// Negative control / cap: attempt 11 must NOT schedule another retry.
			VpvGuiRetry::RetryTickInput overCap;
			overCap.rendererFailed = true;
			overCap.captureReady = true;
			overCap.nowTick = now + 60000u;
			const auto cap = VpvGuiRetry::StepRendererFailureRetryTick(st, overCap);
			Assert::IsTrue(cap.failureHandled);
			Assert::IsTrue(cap.failure.action == VpvGuiRetry::FailureEventAction::RetryCapReachedLogOnce ||
				cap.failure.action == VpvGuiRetry::FailureEventAction::RetryCapExhausted,
				L"S1: retry cap of 10 must stop scheduling further retries");

			// Clear on Original pathway.
			VpvGuiRetry::RetryDecisionState origSt;
			origSt.attemptsMade = 3u;
			origSt.nextRetryTick = 50000u;
			VpvGuiRetry::RetryTickInput origIn;
			origIn.originalPathway = true;
			origIn.nowTick = 60000u;
			const auto origRes = VpvGuiRetry::StepRendererFailureRetryTick(origSt, origIn);
			Assert::IsTrue(origRes.poll.clearRetryForOriginal);
			Assert::AreEqual<uint32_t>(0u, origSt.attemptsMade);
			Assert::AreEqual<uint64_t>(0u, origSt.nextRetryTick);

			// Clear on sustained rendering past RendererFailureRetryStableRenderingMs().
			VpvGuiRetry::RetryDecisionState renderSt;
			renderSt.attemptsMade = 2u;
			VpvGuiRetry::RetryTickInput renderIn;
			renderIn.rendererPresent = true;
			renderIn.rendererRendering = true;
			renderIn.renderingSinceTick = 1000u;
			renderIn.nowTick = 1000u + RendererFailureRetryStableRenderingMs() + 1u;
			const auto renderRes = VpvGuiRetry::StepRendererFailureRetryTick(renderSt, renderIn);
			Assert::IsTrue(renderRes.poll.clearRetryForSustainedRendering);
			Assert::AreEqual<uint32_t>(0u, renderSt.attemptsMade);
		}
	};
}
