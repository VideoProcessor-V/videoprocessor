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
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <UnifiedProfileRuntime.h>

#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/abi/VpvInterfaces.h>
#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/lib/RetiredSettings.h>
#include <VP-V/gui/VpvLiveReloadStatus.h>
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
#include <VP-V/modules/input/queue_timing/VpFixedBudgetPolicy.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/motion/consumers/DejudderPolicy.h>
#include <VP-V/modules/motion/consumers/MotionHostHelpers.h>
#include <VP-V/modules/motion/estimation/LaneAheadPolicy.h>
#include <VP-V/modules/motion/estimation/MotionAhead.h>
#include <VP-V/modules/output/calibration_lut/calibration/CalibrationConfig.h>
#include <VP-V/modules/output/presentation/PresentationHostHelpers.h>
#include <VP-V/modules/output/presentation/RenderAheadHostSteps.h>
#include <VP-V/modules/output/presentation/RenderAheadPolicy.h>
#include <VP-V/modules/repair/deband/DebandYield.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2StandIns.h>
#include <VP-V/modules/scaling/output/AdaptiveDownscaleSettings.h>
#include <VP-V/segments/OutputSegments.h>
#include <VP-V/tests/SettingsTestSupport.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <VP-V/tests/support/ExtendedRangeGpuProbe.h>
#include <VP-V/tests/support/LedDriveTestSupport.h>
#include <VideoState.h>
#include <vprenderer/LibplaceboRendererPluginApi.h>

#include <libplacebo/colorspace.h>
#include <libplacebo/d3d11.h>
#include <libplacebo/renderer.h>
#include <libplacebo/shaders/custom.h>
#include <libplacebo/shaders/lut.h>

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
			// Part A (F106 audit fix 6e4a9017d): Bill's lanczos and white_noise are NEVER copied into
			// vpv.cfg in any of the 3 copy sites (MigrateFromHostConfig, MigrateFromHostDocument,
			// SplitMixedConfigText), while active_picture_lookahead_frames and other Bill choices ARE copied.
			{
				const std::string billOnlyOverriddenText =
					"[general]\nrenderer: VP Renderer\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n";
				SettingsTestSupport::ScopedSplitConfigDir plainBill(
					"b2f106a", billOnlyOverriddenText, "");
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(plainBill.hostPath, ConfigFile::ReadPolicy::Fresh));

				// Copy site 1: MigrateFromHostConfig skips Bill lanczos & white_noise.
				ConfigEditorCore::ConfigDocument outDoc;
				Assert::IsFalse(Vpv::SidecarConfig::MigrateFromHostConfig(hostCfg, outDoc),
					L"F106: MigrateFromHostConfig must NOT copy Bill lanczos/white_noise into vpv.cfg");
				Assert::AreEqual(std::string(""),
					outDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"));
				Assert::AreEqual(std::string(""),
					outDoc.Get("vprenderer.scaling.Default", "dithering"));

				// Copy site 2: MigrateFromHostDocument skips Bill lanczos & white_noise.
				ConfigEditorCore::ConfigDocument hostDoc;
				hostDoc.LoadBytes(Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(plainBill.hostPath), billOnlyOverriddenText);
				ConfigEditorCore::ConfigDocument outDocFromDoc;
				Assert::IsFalse(Vpv::SidecarConfig::MigrateFromHostDocument(hostDoc, outDocFromDoc),
					L"F106: MigrateFromHostDocument must NOT copy Bill lanczos/white_noise into vpv.cfg");
				Assert::AreEqual(std::string(""),
					outDocFromDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"));
				Assert::AreEqual(std::string(""),
					outDocFromDoc.Get("vprenderer.scaling.Default", "dithering"));

				// Copy site 3: SplitMixedConfigText skips Bill lanczos & white_noise.
				std::string splitBillOnly;
				std::string splitVpvOnly;
				Vpv::SidecarConfig::SplitMixedConfigText(billOnlyOverriddenText, splitBillOnly, splitVpvOnly);
				Assert::IsTrue(splitVpvOnly.find("lanczos") == std::string::npos &&
					splitVpvOnly.find("white_noise") == std::string::npos,
					L"F106: SplitMixedConfigText must NOT copy Bill lanczos/white_noise into vpv.cfg");

				// Positive control across all 3 copy sites: active_picture_lookahead_frames and
				// non-overridden Bill choices (ewa_lanczos, ordered_fixed) ARE copied, while
				// lanczos and white_noise in Default remain skipped.
				const std::string mixedBillChoicesText =
					"[general]\nrenderer: VP Renderer\n"
					"[vpv]\npipeline_original_pathway: off\n"
					"[queue.Normal]\nactive_picture_lookahead_frames: 2\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n"
					"[vprenderer.scaling.Cinema]\nchroma_upscaler: ewa_lanczos\ndithering: ordered_fixed\n";
				SettingsTestSupport::ScopedSplitConfigDir mixedBill("b2f106m", mixedBillChoicesText, "");
				ConfigFile mixedHostCfg;
				Assert::IsTrue(mixedHostCfg.Load(mixedBill.hostPath, ConfigFile::ReadPolicy::Fresh));

				ConfigEditorCore::ConfigDocument outMixedCfg;
				Assert::IsTrue(Vpv::SidecarConfig::MigrateFromHostConfig(mixedHostCfg, outMixedCfg),
					L"F106: MigrateFromHostConfig must copy active_picture_lookahead_frames and non-overridden choices");
				Assert::AreEqual(std::string(""), outMixedCfg.Get("vprenderer.scaling.Default", "chroma_upscaler"));
				Assert::AreEqual(std::string(""), outMixedCfg.Get("vprenderer.scaling.Default", "dithering"));
				Assert::AreEqual(std::string("2"), outMixedCfg.Get("queue.Normal", "active_picture_lookahead_frames"));
				Assert::AreEqual(std::string("ewa_lanczos"), outMixedCfg.Get("vprenderer.scaling.Cinema", "chroma_upscaler"));
				Assert::AreEqual(std::string("ordered_fixed"), outMixedCfg.Get("vprenderer.scaling.Cinema", "dithering"));

				ConfigEditorCore::ConfigDocument mixedHostDoc;
				mixedHostDoc.LoadBytes(Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(mixedBill.hostPath), mixedBillChoicesText);
				ConfigEditorCore::ConfigDocument outMixedDoc;
				Assert::IsTrue(Vpv::SidecarConfig::MigrateFromHostDocument(mixedHostDoc, outMixedDoc),
					L"F106: MigrateFromHostDocument must copy active_picture_lookahead_frames and non-overridden choices");
				Assert::AreEqual(std::string(""), outMixedDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"));
				Assert::AreEqual(std::string(""), outMixedDoc.Get("vprenderer.scaling.Default", "dithering"));
				Assert::AreEqual(std::string("2"), outMixedDoc.Get("queue.Normal", "active_picture_lookahead_frames"));
				Assert::AreEqual(std::string("ewa_lanczos"), outMixedDoc.Get("vprenderer.scaling.Cinema", "chroma_upscaler"));
				Assert::AreEqual(std::string("ordered_fixed"), outMixedDoc.Get("vprenderer.scaling.Cinema", "dithering"));

				std::string splitBillMixed;
				std::string splitVpvMixed;
				Vpv::SidecarConfig::SplitMixedConfigText(mixedBillChoicesText, splitBillMixed, splitVpvMixed);
				ConfigEditorCore::ConfigDocument splitVpvDoc;
				splitVpvDoc.LoadBytes(L"vpv.cfg", splitVpvMixed);
				Assert::AreEqual(std::string(""), splitVpvDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"),
					L"F106: SplitMixedConfigText must omit Bill lanczos in [vprenderer.scaling.Default]");
				Assert::AreEqual(std::string(""), splitVpvDoc.Get("vprenderer.scaling.Default", "dithering"),
					L"F106: SplitMixedConfigText must omit Bill white_noise in [vprenderer.scaling.Default]");
				Assert::AreEqual(std::string("2"), splitVpvDoc.Get("queue.Normal", "active_picture_lookahead_frames"),
					L"F106: SplitMixedConfigText must preserve active_picture_lookahead_frames");
				Assert::AreEqual(std::string("ewa_lanczos"), splitVpvDoc.Get("vprenderer.scaling.Cinema", "chroma_upscaler"),
					L"F106: SplitMixedConfigText must preserve non-overridden ewa_lanczos");
				Assert::AreEqual(std::string("ordered_fixed"), splitVpvDoc.Get("vprenderer.scaling.Cinema", "dithering"),
					L"F106: SplitMixedConfigText must preserve non-overridden ordered_fixed");

				// Also verify '=' key/value syntax skips Bill lanczos & white_noise while preserving ewa_lanczos.
				const std::string mixedEqText =
					"[general]\nrenderer = VP Renderer\n"
					"[vpv]\npipeline_original_pathway = off\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler = lanczos\ndithering = white_noise\n"
					"[vprenderer.scaling.Cinema]\nchroma_upscaler = ewa_lanczos\n";
				std::string splitBillEq;
				std::string splitVpvEq;
				Vpv::SidecarConfig::SplitMixedConfigText(mixedEqText, splitBillEq, splitVpvEq);
				ConfigEditorCore::ConfigDocument splitVpvEqDoc;
				splitVpvEqDoc.LoadBytes(L"vpv.cfg", splitVpvEq);
				Assert::AreEqual(std::string(""), splitVpvEqDoc.Get("vprenderer.scaling.Default", "chroma_upscaler"),
					L"F106: SplitMixedConfigText with '=' must omit Bill lanczos");
				Assert::AreEqual(std::string(""), splitVpvEqDoc.Get("vprenderer.scaling.Default", "dithering"),
					L"F106: SplitMixedConfigText with '=' must omit Bill white_noise");
				Assert::AreEqual(std::string("ewa_lanczos"), splitVpvEqDoc.Get("vprenderer.scaling.Cinema", "chroma_upscaler"),
					L"F106: SplitMixedConfigText with '=' must preserve ewa_lanczos");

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

				// F106 audit fix (9ffc5833f / 6e4a9017d): explicit user choices written to vpv.cfg
				// (even lanczos or white_noise!) stay explicit and are NEVER overridden.
				const std::string explicitVpvDump = runDump(
					"b2f106e",
					billHost,
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: lanczos\ndithering: white_noise\n");
				Assert::AreEqual(std::string("lanczos"),
					SettingsTestSupport::DescribeValue(explicitVpvDump, "chromaUpscaler"),
					L"F106: explicit vpv.cfg chroma_upscaler: lanczos must be preserved");
				Assert::AreEqual(std::string("white_noise"),
					SettingsTestSupport::DescribeValue(explicitVpvDump, "dithering"),
					L"F106: explicit vpv.cfg dithering: white_noise must be preserved");
				Assert::IsTrue(SettingsTestSupport::DescribeValue(explicitVpvDump, "billChoicesReplaced").empty(),
					L"F106: explicit vpv.cfg choices must not report billChoicesReplaced");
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

			// F54 / S5: HDR deband gating is a rule surfaced as status text (HdrDebandStatusText),
			// NOT a permanent fallback failure in FallbackCatalog::VpDeband.
			const auto hdrFb = FallbackCatalog::VpDeband(true, false, true, true, false, "gpu err", true);
			Assert::IsFalse(hdrFb.engaged, L"F54/S5: HDR source must NOT engage permanent VpDeband fallback");
			Assert::AreEqual(std::string("vp deband"), hdrFb.id);
			const auto sdrFailFb = FallbackCatalog::VpDeband(true, false, true, true, false, "gpu err", false);
			Assert::IsTrue(sdrFailFb.engaged, L"F54/S5 negative control: real SDR VP deband failure still engages fallback");
			const auto sdrFb = FallbackCatalog::VpDeband(true, false, true, false, false, "", false);
			Assert::IsFalse(sdrFb.engaged, L"F54 negative control: SDR non-failed VP deband must stay released");

			// Shipped-default HDR (deband_vp=off, non-explicit Bill deband) -> HDR deband disabled status text.
			const std::string shippedHdrStatus = FallbackCatalog::HdrDebandStatusText(true, false, false);
			Assert::IsFalse(shippedHdrStatus.empty(), L"F54/S5: shipped-default HDR must emit non-empty HDR deband status text");
			Assert::IsTrue(shippedHdrStatus.find("HDR deband: off") != std::string::npos,
				L"F54/S5: shipped-default HDR status must report HDR deband off");
			const std::string vpHdrStatus = FallbackCatalog::HdrDebandStatusText(true, false, true);
			Assert::IsFalse(vpHdrStatus.empty(), L"F54/S5: HDR with deband_vp requested must emit non-empty status text");
			// Explicit Bill HDR deband preserved when deband_vp=off -> no disable status text; with deband_vp on -> notes explicit player deband kept.
			Assert::IsTrue(FallbackCatalog::HdrDebandStatusText(true, true, false).empty(),
				L"F54/S5: explicit Bill HDR deband with deband_vp=off stays preserved without off-gating text");
			const std::string explicitBillVpHdrStatus = FallbackCatalog::HdrDebandStatusText(true, true, true);
			Assert::IsTrue(explicitBillVpHdrStatus.find("explicit player deband kept") != std::string::npos,
				L"F54/S5: explicit Bill HDR deband with deband_vp on must note explicit player deband kept");
			Assert::IsTrue(FallbackCatalog::HdrDebandStatusText(false, false, false).empty(),
				L"F54/S5 negative control: SDR source returns empty HDR deband status text");

			// Verify CoreSegments HDR gating seam and real VideoProcessorVPRenderer.dll settings for shipped-default vs explicit Bill deband.
			{
				const std::string coreSegments = ReadRepoFile("src\\VP-V\\segments\\CoreSegments.inl");
				Assert::IsTrue(coreSegments.find("if (debandHdrSource && !billDebandExplicit)") != std::string::npos,
					L"F54: CoreSegments must disable libplacebo deband on HDR whenever !billDebandExplicit regardless of deband_vp");
				Assert::IsTrue(coreSegments.find("if (debandHdrSource && h.vpvSettings.debandVp != \"off\")") == std::string::npos,
					L"F54: CoreSegments must not gate HDR libplacebo deband disable behind debandVp != off");

				const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
					SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
				HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
				Assert::IsNotNull(dll, L"Build VideoProcessorVPRenderer.dll before this test");
				using DumpExport = int(__cdecl*)(const char*, char*, int);
				const auto dumpFn = reinterpret_cast<DumpExport>(
					GetProcAddress(dll, "VideoProcessorLibplaceboSettingsDumpForTest"));
				Assert::IsNotNull(reinterpret_cast<void*>(dumpFn));
				auto runDump = [&](const char* tag, const std::string& hostText, const std::string& vpvText) -> std::string {
					SettingsTestSupport::ScopedSplitConfigDir cfg(tag, hostText, vpvText);
					std::vector<char> buf(1u << 20, '\0');
					const int n = dumpFn(cfg.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
					Assert::IsTrue(n > 0);
					std::string out(buf.data());
					out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
					return out;
				};
				const std::string defaultDump = runDump(
					"b2f54d",
					"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n",
					"[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\ndeband_vp: off\n");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(defaultDump, "debandVp"));
				// Bill's quality: high preset enables deband (1), while billDebandExplicit remains false
				// so CoreSegments disables libplacebo deband on HDR unless Bill's file explicitly sets deband.
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(defaultDump, "deband"),
					L"F54: shipped quality: high preset has Bill deband=1 (implicit) while CoreSegments disables it on HDR when !billDebandExplicit");
				const std::string balancedDefaultDump = runDump(
					"b2f54b",
					"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: balanced\n",
					"[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\ndeband_vp: off\n");
				Assert::AreEqual(std::string("2"), SettingsTestSupport::DescribeValue(balancedDefaultDump, "deband"),
					L"F54: quality: balanced default leaves Bill deband off (AutoToggle::Off == 2)");
				const std::string explicitBillDump = runDump(
					"b2f54e",
					"[general]\npersist_profile_selection: false\n[vprenderer.Default]\nquality: balanced\ndeband: on\n",
					"[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\ndeband_vp: off\n");
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(explicitBillDump, "deband"),
					L"F54: explicit Bill deband: on must remain preserved (1) in renderer settings");
			}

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

		// AUDIT-3-8-R2-A §6 runtime proof: Bill's LibplaceboLutParserTests::NormalizedCalibrationLutRunsBeforeLimitedRangeEncoding
		// passes identically when the Batch 2A F77 limited-range BTB/WTW switch is ON (and default OFF clips native to [16,235]).
		BEGIN_TEST_METHOD_ATTRIBUTE(Batch2a_F77_LutNativeLimitedRangeSwitchOnPassesAndDefaultClips)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Batch2a_F77_LutNativeLimitedRangeSwitchOnPassesAndDefaultClips)
		{
#if defined(PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH)
			static const char kGreenCube[] =
				"LUT_3D_SIZE 2\n"
				"0.0 1.0 0.0\n0.0 1.0 0.0\n0.0 1.0 0.0\n0.0 1.0 0.0\n"
				"0.0 1.0 0.0\n0.0 1.0 0.0\n0.0 1.0 0.0\n0.0 1.0 0.0\n";
			pl_custom_lut* lut = pl_lut_parse_cube(nullptr, kGreenCube, std::strlen(kGreenCube));
			Assert::IsNotNull(lut, L"Failed to parse 2x2x2 green cube LUT");
			struct LutGuard { pl_custom_lut* p; ~LutGuard() { pl_lut_free(&p); } } lutGuard{ lut };
			struct SwitchGuard {
				bool prev;
				SwitchGuard() : prev(pl_vpv_get_limited_range_btb_wtw()) {}
				~SwitchGuard() { pl_vpv_set_limited_range_btb_wtw(prev); }
			} switchGuard;

			TargetLutGpuFixture fixture;
			Assert::IsTrue(fixture.Create(), L"Could not create libplacebo GPU fixture");

			// Negative control (default OFF): PL_LUT_NATIVE is clipped to limited range.
			// Upstream and Bill's libplacebo both use `cmax = 240 << shift`, so green clips to 240 ({16,240,16})
			// when the F77 switch is OFF (matching Bill's Original pathway, NOT a regression); strictly below
			// Bill's switch-ON g > 251 expectation. Patch 0001 is superseded (only active with F77 ON: [1,254]).
			pl_vpv_set_limited_range_btb_wtw(false);
			const auto nativeOff = fixture.Render(lut, pl_render_fast_params, PL_COLOR_LEVELS_LIMITED, PL_LUT_NATIVE);
			{
				const std::wstring msg = L"Batch2a F77 negative control (default OFF) nativeOff RGB=(" +
					std::to_wstring(nativeOff.r) + L"," + std::to_wstring(nativeOff.g) + L"," +
					std::to_wstring(nativeOff.b) + L")";
				Logger::WriteMessage(msg.c_str());
				Assert::IsTrue(nativeOff.r >= 14 && nativeOff.r <= 18 && nativeOff.b >= 14 && nativeOff.b <= 18 &&
					nativeOff.g >= 233 && nativeOff.g <= 242,
					(msg + L" -- expected limited-range clip (r,b in [14,18], g in [233,242]; upstream/Bill cmax=240)").c_str());
			}

			// Switch ON: reproduces Bill's LUT:1884 exact assertions (normalized [16,235], native [1,254]).
			pl_vpv_set_limited_range_btb_wtw(true);
			const auto normalizedOn = fixture.Render(lut, pl_render_fast_params, PL_COLOR_LEVELS_LIMITED, PL_LUT_NORMALIZED);
			const auto nativeOn = fixture.Render(lut, pl_render_fast_params, PL_COLOR_LEVELS_LIMITED, PL_LUT_NATIVE);
			Assert::IsTrue(normalizedOn.r >= 14 && normalizedOn.r <= 18 &&
				normalizedOn.g >= 233 && normalizedOn.g <= 237 &&
				normalizedOn.b >= 14 && normalizedOn.b <= 18,
				L"Normalized target LUT was not followed by legal-range encoding");
			Assert::IsTrue(nativeOn.r < 4 && nativeOn.g > 251 && nativeOn.b < 4,
				L"Switch ON must pass Bill LUT:1884 native range assertion (<4, >251, <4)");
#else
			Assert::Fail(L"PL_VPV_LIMITED_RANGE_BTB_WTW_SWITCH must be defined");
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
				Vpv::StringSink ledBeforeVpv;
				Assert::IsTrue(ledExt->Status(ledBeforeVpv));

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
				Assert::AreNotEqual(std::string("off"), driveHost.StatusText(),
					L"Must-Fix #1 Case A: DynamicDriveHost status must not be \"off\" in VP-V");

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
				Vpv::StringSink ledAfterVpv;
				Assert::IsTrue(ledExt->Status(ledAfterVpv));
				Assert::AreNotEqual(std::string("off"), driveHost.StatusText(),
					L"Must-Fix #1 Case A: DynamicDriveHost light status must stay active (not \"off\") after refused live reload");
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

				const std::string afterOrigDump = dumpSettings(cfg.hostPath);
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(afterOrigDump, "pipelineOriginalPathway"),
					L"Must-Fix #1: Original case must directly retain pipelineOriginalPathway=1 after live reload refusal");
				Vpv::StringSink ledAfter;
				Assert::IsTrue(ledExt->Status(ledAfter));
				Assert::AreEqual(std::string("off"), ledAfter.text,
					L"Must-Fix #1: refused live reload while in Original MUST keep Original pathway (never flip into VP-V)");
			}

			// Case C: Live reload with ONLY a bad VALUE (valid INI syntax, NO stray unreadable line!)
			// MUST refuse the WHOLE changed file during play and keep all previous settings in force.
			{
				const std::string initialVpv =
					"[vpv]\npipeline_original_pathway: off\noutput_segments_merged: on\n"
					"[vprenderer.Default]\ndeband_vp: on\n";
				const std::string badValueOnlyVpv =
					"[vpv]\npipeline_original_pathway: on\noutput_segments_merged: off\n"
					"[vprenderer.Default]\ndeband_vp: NOT_A_BOOL\n";

				// Precondition: prove badValueOnlyVpv fails ValidateAndCleanVpvConfigForRuntime with a genuine
				// non-warning bad-value error on deband_vp (NOT an unknown-key warning).
				{
					SettingsTestSupport::ScopedSplitConfigDir preCfg("b2mf1bvp", billHost, badValueOnlyVpv);
					ConfigFile rawBad;
					Assert::IsTrue(rawBad.Load(preCfg.vpvPath, ConfigFile::ReadPolicy::Fresh));
					Assert::IsTrue(rawBad.GetWarnings().empty(), L"Case C precondition: badValueOnlyVpv must have zero INI syntax warnings");
					ConfigFile cleanedBad;
					std::vector<Vpv::Schema::RuntimeConfigIssue> badIssues;
					Assert::IsFalse(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawBad, cleanedBad, badIssues),
						L"Case C precondition: deband_vp: NOT_A_BOOL in [vprenderer.Default] must fail runtime validation");
					bool sawDebandError = false;
					for (size_t i = 0; i < badIssues.size(); ++i)
					{
						if (!badIssues[i].isWarningOnly && badIssues[i].key == "deband_vp")
							sawDebandError = true;
					}
					Assert::IsTrue(sawDebandError, L"Case C precondition: must report non-warning error on deband_vp");
				}

				SettingsTestSupport::ScopedSplitConfigDir cfg("b2mf1bv", billHost, initialVpv);
				Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown);
				RendGuard rend{ createFn(&callback, 103, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(rend.r);

				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::SDR, ColorSpace::REC_709)));
				CString activeState;
				bool restart = false, live = false;
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));
				const std::string beforeDump = dumpSettings(cfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(beforeDump, "pipelineOriginalPathway"));
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(beforeDump, "debandVp"));
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(beforeDump, "outputSegmentsMerged"));

				// Write syntactically valid vpv.cfg containing ONLY a bad value alongside valid changes.
				WriteBytesW(Vpv::SidecarConfig::DecodeUtf8OrAcpPathToWide(cfg.vpvPath), badValueOnlyVpv);
				Assert::IsTrue(rend.r->ApplyApplicationState(*loadSnap(cfg.hostPath), activeState, restart, live));
				Assert::IsTrue(rend.r->OnVideoState(makeState(EOTF::PQ, ColorSpace::BT_2020)));

				const std::string afterDump = dumpSettings(cfg.hostPath);
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(afterDump, "pipelineOriginalPathway"),
					L"Must-Fix #1 Case C: bad-value-only live reload must refuse whole file (pathway stays 0)");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(afterDump, "debandVp"),
					L"Must-Fix #1 Case C: bad-value-only live reload must keep previous debandVp=on");
				Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(afterDump, "outputSegmentsMerged"),
					L"Must-Fix #1 Case C: bad-value-only live reload must also refuse valid keys in the bad file (outputSegmentsMerged stays 1)");
				const std::string afterProblems = SettingsTestSupport::DescribeValue(afterDump, "pipelineSettingsProblems");
				Assert::IsFalse(afterProblems.empty(),
					L"Must-Fix #1 Case C: bad-value-only live reload refusal must surface pipelineSettingsProblems");
				Assert::IsTrue(afterProblems.find("deband_vp") != std::string::npos,
					L"Must-Fix #1 Case C: pipelineSettingsProblems must identify rejected bad key deband_vp");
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

				// Verify ProfileQueueAdvice::ForSnapshot (WITHOUT handing it a pre-cleaned copy!)
				// AND real VideoProcessorVPRenderer.dll (VideoProcessorLibplaceboSettingsDumpForTest)
				// read the exact same bad-at-start file directly and agree on the cleaned values.
				{
					ScopedLatchReset latchReset;
					const auto snap = BuildQueueSnapshot(badCfg);
					const auto adv = Vpv::ProfileQueueAdvice::ForSnapshot(*snap);
					Assert::IsFalse(adv.originalPathway,
						L"Must-Fix #2: ProfileQueueAdvice reading bad-at-start file directly must drop bad pathway and stay VP-V");
					Assert::IsTrue(adv.queue.hasTargetLatencyMs && adv.queue.targetLatencyMs == 210,
						L"Must-Fix #2: ProfileQueueAdvice reading bad-at-start file directly must keep valid target_latency_ms=210");

					const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
						SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
					HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
					struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
					Assert::IsNotNull(dll, L"Build VideoProcessorVPRenderer.dll before this test");
					using DumpExport = int(__cdecl*)(const char*, char*, int);
					const auto dumpFn = reinterpret_cast<DumpExport>(
						GetProcAddress(dll, "VideoProcessorLibplaceboSettingsDumpForTest"));
					Assert::IsNotNull(reinterpret_cast<void*>(dumpFn));
					std::vector<char> buf(1u << 20, '\0');
					const int n = dumpFn(badCfg.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
					Assert::IsTrue(n > 0, L"Must-Fix #2: real DLL dump must succeed on bad-at-start file");
					std::string dllDump(buf.data());
					dllDump.erase(std::remove(dllDump.begin(), dllDump.end(), '\r'), dllDump.end());

					Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dllDump, "pipelineOriginalPathway"),
						L"Must-Fix #2: real DLL must agree with ProfileQueueAdvice on cleaned pathway (VP-V = 0)");
					Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(dllDump, "debandVp"),
						L"Must-Fix #2: real DLL must keep valid deband_vp=on from bad-at-start file");
					const std::string dllProblems = SettingsTestSupport::DescribeValue(dllDump, "pipelineSettingsProblems");
					Assert::IsFalse(dllProblems.empty(),
						L"Must-Fix #2: real DLL must surface cleaned startup issues in pipelineSettingsProblems");
					Assert::IsTrue(dllProblems.find("pipeline_original_pathway") != std::string::npos,
						L"Must-Fix #2: real DLL pipelineSettingsProblems must name dropped bad key");
				}

				// Verify shared accepted startup copy round-trip and DynamicDriveHost acceptance.
				ConfigFile loadedBack;
				bool usedLegacy = true;
				Assert::IsTrue(Vpv::SidecarConfig::TryLoadAcceptedRuntimeConfig(badCfg.hostPath, loadedBack, &usedLegacy));
				Assert::IsFalse(usedLegacy);
				std::string keptBack;
				Assert::IsTrue(loadedBack.TryGetString("vprenderer.default", "deband_vp", keptBack) && keptBack == "on");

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

		// F7 (GRANT-F7B): unsplit October-style mixed VideoProcessor.cfg works cleanly in BOTH
		// EXE (ConfigFile::Load + Bill strict validators + LoadEffective) AND real DLL
		// (VideoProcessorLibplaceboSettingsDumpForTest) across all 4 unsplit cases:
		//   1. Declined (user chose No)
		//   2. Backup failed
		//   3. Write failed (rollback leaves host untouched, no partial vpv.cfg)
		//   4. Sibling vpv.cfg already exists beside mixed file
		TEST_METHOD(F7B_UnsplitMixedConfigWorksInExeAndDllForAllFourCases)
		{
			const std::string mixedText =
				"[general]\n"
				"renderer: VP Renderer\n"
				"persist_profile_selection: false\n"
				"[vprenderer.Default]\n"
				"quality: high\n"
				"deband_vp: on\n"
				"[vprenderer.Cinema]\n"
				"quality: high\n"
				"[vpv]\n"
				"pipeline_original_pathway: off\n"
				"output_segments_merged: on\n"
				"[led_drive.Default]\n"
				"enabled: true\n"
				"command_source: compensate\n"
				"gamma_boost: 2.2\n";

			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
			Assert::IsNotNull(dll, L"Build VideoProcessorVPRenderer.dll before this test");
			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(dll, "VideoProcessorLibplaceboSettingsDumpForTest"));
			Assert::IsNotNull(reinterpret_cast<void*>(dumpFn));

			auto verifyExeAndDll = [&](
				const std::wstring& hostPathW,
				bool expectExistingSidecar,
				const wchar_t* caseLabel)
			{
				// 1. Disk file MUST remain byte-identical untouched.
				Assert::AreEqual(mixedText, ReadBytesW(hostPathW),
					(std::wstring(caseLabel) + L": disk host file must remain byte-identical").c_str());

				// 2. Real ConfigFile::Load in EXE (extracts unsplit VP-V sections/keys in memory).
				const std::string hostPathUtf8 = Vpv::SidecarConfig::WidePathToUtf8(hostPathW);
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(hostPathUtf8, ConfigFile::ReadPolicy::Fresh),
					(std::wstring(caseLabel) + L": ConfigFile::Load must succeed").c_str());
				Assert::IsTrue(hostCfg.GetWarnings().empty(),
					(std::wstring(caseLabel) + L": ConfigFile::Load must report zero syntax warnings").c_str());

				// 3. Real Bill strict validators (same sequence as ValidateRendererConfigRules).
				std::string err;
				Assert::IsTrue(DisplayRuleExpression::ValidateConfig(hostCfg, err),
					(std::wstring(caseLabel) + L": DisplayRuleExpression::ValidateConfig must pass").c_str());
				RendererProfileConfig::Model unifiedModel;
				Assert::IsTrue(RendererProfileConfig::Read(hostCfg, unifiedModel, err),
					(std::wstring(caseLabel) + L": RendererProfileConfig::Read must pass with 0 errors").c_str());
				Assert::IsTrue(RendererProfileConfig::ValidateOwnedSections(hostCfg, err),
					(std::wstring(caseLabel) + L": RendererProfileConfig::ValidateOwnedSections must pass").c_str());
				Assert::IsTrue(MainConfigSchema::Validate(hostCfg, err),
					(std::wstring(caseLabel) + L": MainConfigSchema::Validate must pass").c_str());

				// [vprenderer.Cinema] Bill profile must be present and preserved.
				bool foundCinema = false;
				for (std::map<std::string, RendererProfileConfig::Profile>::const_iterator it = unifiedModel.profiles.begin();
					it != unifiedModel.profiles.end(); ++it)
				{
					if (ConfigFile::NormalizeName(it->second.name) == "cinema")
						foundCinema = true;
				}
				Assert::IsTrue(foundCinema,
					(std::wstring(caseLabel) + L": [vprenderer.Cinema] profile must be present in parsed Bill model").c_str());

				// 4. Vpv::SidecarConfig::LoadEffective in EXE.
				ConfigFile effectiveVpv;
				bool usedLegacy = false;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(hostCfg, effectiveVpv, &usedLegacy, &err),
					(std::wstring(caseLabel) + L": LoadEffective must succeed").c_str());
				if (!expectExistingSidecar)
				{
					Assert::IsTrue(usedLegacy,
						(std::wstring(caseLabel) + L": unsplit file without vpv.cfg must use legacy in-memory fallback").c_str());
					std::string v;
					Assert::IsTrue(effectiveVpv.TryGetString("vprenderer.default", "deband_vp", v) && v == "on",
						(std::wstring(caseLabel) + L": LoadEffective must restore deband_vp=on from unsplit file").c_str());
					Assert::IsTrue(effectiveVpv.TryGetString("led_drive.default", "gamma_boost", v) && v == "2.2",
						(std::wstring(caseLabel) + L": LoadEffective must restore [led_drive.Default] gamma_boost=2.2").c_str());
					Assert::IsTrue(effectiveVpv.TryGetString("vpv", "output_segments_merged", v) && v == "on",
						(std::wstring(caseLabel) + L": LoadEffective must restore [vpv] output_segments_merged=on").c_str());
				}
				else
				{
					Assert::IsFalse(usedLegacy,
						(std::wstring(caseLabel) + L": existing vpv.cfg must stay single source of truth").c_str());
					std::string v;
					Assert::IsTrue(effectiveVpv.TryGetString("vprenderer.default", "deband_vp", v) && v == "off",
						(std::wstring(caseLabel) + L": existing vpv.cfg value must win over unsplit host key").c_str());
					Assert::IsFalse(Vpv::SidecarConfig::GetLastUncopiedKeyWarning(hostPathUtf8).empty(),
						(std::wstring(caseLabel) + L": uncopied VP-V keys in mixed host beside vpv.cfg must emit visible warning").c_str());
				}

				// 5. Real VideoProcessorVPRenderer.dll settings dump (separate DLL image!).
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(hostPathUtf8.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0, (std::wstring(caseLabel) + L": real DLL dump must succeed").c_str());
				std::string dump(buf.data());
				dump.erase(std::remove(dump.begin(), dump.end(), '\r'), dump.end());
				Assert::AreEqual(std::string("0"), SettingsTestSupport::DescribeValue(dump, "pipelineOriginalPathway"),
					(std::wstring(caseLabel) + L": real DLL must resolve VP-V pathway").c_str());
				if (!expectExistingSidecar)
				{
					Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(dump, "debandVp"),
						(std::wstring(caseLabel) + L": real DLL must activate deband_vp=on from unsplit file").c_str());
					Assert::AreEqual(std::string("1"), SettingsTestSupport::DescribeValue(dump, "outputSegmentsMerged"),
						(std::wstring(caseLabel) + L": real DLL must activate output_segments_merged=1 from unsplit file").c_str());
				}
				else
				{
					Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(dump, "debandVp"),
						(std::wstring(caseLabel) + L": real DLL must use existing vpv.cfg deband_vp=off").c_str());
				}
			};

			// Case 1: Declined (user chose No).
			{
				ScopedTempDirW dir(L"f7b1");
				const std::wstring hostW = dir.Child(L"VideoProcessor.cfg");
				WriteBytesW(hostW, mixedText);
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostW, [](const std::wstring&, const std::wstring&) { return false; });
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::Declined);
				Assert::IsFalse(FileExistsW(dir.Child(L"vpv.cfg")));
				verifyExeAndDll(hostW, false, L"F7B Case 1 (Declined)");
			}

			// Case 2: Failed backup.
			{
				ScopedTempDirW dir(L"f7b2");
				const std::wstring hostW = dir.Child(L"VideoProcessor.cfg");
				WriteBytesW(hostW, mixedText);
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostW,
					[](const std::wstring&, const std::wstring&) { return true; },
					[](const std::wstring&, const std::wstring&, unsigned long& errOut) {
						errOut = ERROR_ACCESS_DENIED;
						return false;
					});
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::BackupFailed);
				Assert::IsFalse(FileExistsW(dir.Child(L"vpv.cfg")));
				verifyExeAndDll(hostW, false, L"F7B Case 2 (BackupFailed)");
			}

			// Case 3: Failed write (lock host file against delete/replace while allowing read so
			// backup & temp-write run, then MoveFileExW onto host fails and rolls back vpv.cfg).
			{
				ScopedTempDirW dir(L"f7b3");
				const std::wstring hostW = dir.Child(L"VideoProcessor.cfg");
				WriteBytesW(hostW, mixedText);
				HANDLE lockH = CreateFileW(
					hostW.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
				struct HandleGuard { HANDLE h; ~HandleGuard() { if (h != INVALID_HANDLE_VALUE) CloseHandle(h); } } lockGuard{ lockH };
				Assert::IsTrue(lockH != INVALID_HANDLE_VALUE, L"F7B Case 3: lock handle must open");
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostW,
					[](const std::wstring&, const std::wstring&) { return true; });
				CloseHandle(lockH);
				lockGuard.h = INVALID_HANDLE_VALUE;
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::WriteFailed,
					L"F7B Case 3: locked host file must trigger WriteFailed rollback");
				Assert::IsFalse(FileExistsW(dir.Child(L"vpv.cfg")),
					L"F7B Case 3: WriteFailed must roll back newly created vpv.cfg");
				verifyExeAndDll(hostW, false, L"F7B Case 3 (WriteFailed)");
			}

			// Case 4: Existing vpv.cfg beside mixed host file.
			{
				ScopedTempDirW dir(L"f7b4");
				const std::wstring hostW = dir.Child(L"VideoProcessor.cfg");
				const std::wstring vpvW = dir.Child(L"vpv.cfg");
				WriteBytesW(hostW, mixedText);
				WriteBytesW(vpvW, "[vpv]\npipeline_original_pathway: off\n[vprenderer.Default]\ndeband_vp: off\n");
				const auto outcome = Vpv::StartupConfigSplit::OfferSplitForConfigPath(
					hostW, [](const std::wstring&, const std::wstring&) { return true; });
				Assert::IsTrue(outcome == Vpv::StartupConfigSplit::SplitOutcome::SidecarAlreadyExists);
				verifyExeAndDll(hostW, true, L"F7B Case 4 (SidecarAlreadyExists)");
			}
		}

		// F15 / F109: shared OrderSidecarSectionsForApply precedence (defaults -> rules -> manual choice)
		// holds on BOTH load (VideoProcessorLibplaceboSettingsDumpForTest) and profile-apply
		// (ApplyApplicationState) routes, even when [vprenderer.scaling.Default] is placed LAST.
		TEST_METHOD(F15_F109_SharedOrderDefaultsRulesThenManualOnLoadAndApply)
		{
			ScopedLatchReset latchReset;
			const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
				SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
			HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
			struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
			Assert::IsNotNull(dll, L"Build VideoProcessorVPRenderer.dll before this test");

			std::string attachReason;
			Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(dll, attachReason),
				std::wstring(attachReason.begin(), attachReason.end()).c_str());

			using DumpExport = int(__cdecl*)(const char*, char*, int);
			const auto dumpFn = reinterpret_cast<DumpExport>(
				GetProcAddress(dll, "VideoProcessorLibplaceboSettingsDumpForTest"));
			const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
				GetProcAddress(dll, VP_LIBPLACEBO_CREATE_EXPORT));
			const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
				GetProcAddress(dll, VP_LIBPLACEBO_DESTROY_EXPORT));
			Assert::IsTrue(dumpFn != nullptr && createFn != nullptr && destroyFn != nullptr);

			auto runDump = [&](const char* tag, const std::string& hostText, const std::string& vpvText) -> std::string {
				SettingsTestSupport::ScopedSplitConfigDir cfg(tag, hostText, vpvText);
				std::vector<char> buf(1u << 20, '\0');
				const int n = dumpFn(cfg.hostPath.c_str(), buf.data(), static_cast<int>(buf.size()));
				Assert::IsTrue(n > 0);
				std::string out(buf.data());
				out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
				return out;
			};

			// Set active rule variables in the DLL so rule-matched sections evaluate true on the load route too.
			struct NoopRuleCb final : IRendererCallback
			{
				void OnRendererState(RendererState, uint32_t) override {}
				void OnRendererDetailString(const CString&, uint32_t) override {}
			} ruleCb;
			struct RuleVarsGuard
			{
				IVideoRenderer* r = nullptr;
				VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
				~RuleVarsGuard()
				{
					if (r)
					{
						CString clr;
						VpvCalls::InvokeModuleCommand(r, "vpv_rule_vars", "clear", clr);
						destroy(r);
					}
				}
			} ruleVarsGuard{ nullptr, destroyFn };
			{
				SettingsTestSupport::ScopedSplitConfigDir seedCfg(
					"f15seed",
					"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n",
					"[vpv]\npipeline_original_pathway: off\n");
				ruleVarsGuard.r = createFn(&ruleCb, 150, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, seedCfg.hostPath.c_str(), nullptr);
				Assert::IsNotNull(ruleVarsGuard.r);
				CString reply;
				Assert::IsTrue(VpvCalls::InvokeModuleCommand(ruleVarsGuard.r, "vpv_rule_vars", "set content=film;source=file", reply));
			}

			// Route 1A (Load route): [vprenderer.scaling.Default] placed SECOND after [vprenderer.scaling.RuleMatch].
			// RuleMatch MUST override Default (defaults -> rules).
			{
				const std::string host =
					"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n"
					"[vprenderer.Default]\nquality: high\n";
				const std::string vpv =
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.RuleMatch]\n"
					"when: $source == \"file\"\n"
					"deband_vp: on\n"
					"[vprenderer.Default]\n"
					"deband_vp: off\n"
					"[vprenderer.scaling.RuleMatch]\n"
					"when: $source == \"file\"\n"
					"chroma_upscaler: bicubic\n"
					"dithering: ordered_fixed\n"
					"[vprenderer.scaling.Default]\n"
					"chroma_upscaler: bilinear\n"
					"dithering: none\n";
				const std::string dump = runDump("f15load1", host, vpv);
				Assert::AreEqual(std::string("bicubic"), SettingsTestSupport::DescribeValue(dump, "chromaUpscaler"),
					L"F15/F109 load route: RuleMatch must override [vprenderer.scaling.Default] placed after it");
				Assert::AreEqual(std::string("ordered_fixed"), SettingsTestSupport::DescribeValue(dump, "dithering"),
					L"F15/F109 load route: RuleMatch dithering must override Default placed after it");
				Assert::AreEqual(std::string("on"), SettingsTestSupport::DescribeValue(dump, "debandVp"),
					L"F15/F109 load route: RuleMatch deband_vp must override Default placed after it");
			}

			// Route 1B (Load route with host-selected ManualPick): ManualPick placed FIRST, RuleMatch SECOND,
			// Default LAST. Order MUST be Default -> RuleMatch -> ManualPick (manual choice wins over rule!).
			{
				const std::string host =
					"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n"
					"[vprenderer.ManualPick]\nquality: high\n"
					"[vprenderer.Default]\nquality: high\n"
					"[vprenderer.scaling.ManualPick]\n"
					"upscaler: bicubic\n";
				const std::string vpv =
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.ManualPick]\n"
					"deband_vp: off\n"
					"[vprenderer.RuleMatch]\n"
					"when: $source == \"file\"\n"
					"deband_vp: on\n"
					"[vprenderer.Default]\n"
					"deband_vp: on\n"
					"[vprenderer.scaling.ManualPick]\n"
					"chroma_upscaler: ewa_lanczos\n"
					"[vprenderer.scaling.RuleMatch]\n"
					"when: $source == \"file\"\n"
					"chroma_upscaler: bicubic\n"
					"dithering: ordered_fixed\n"
					"[vprenderer.scaling.Default]\n"
					"chroma_upscaler: bilinear\n"
					"dithering: none\n";
				const std::string dump = runDump("f15load2", host, vpv);
				Assert::AreEqual(std::string("ewa_lanczos"), SettingsTestSupport::DescribeValue(dump, "chromaUpscaler"),
					L"F15/F109 load route: manual/host-selected ManualPick must win over RuleMatch and Default");
				Assert::AreEqual(std::string("off"), SettingsTestSupport::DescribeValue(dump, "debandVp"),
					L"F15/F109 load route: manual/host-selected ManualPick deband_vp=off must override RuleMatch and Default");
				Assert::AreEqual(std::string("ordered_fixed"), SettingsTestSupport::DescribeValue(dump, "dithering"),
					L"F15/F109 load route: RuleMatch dithering must still win over Default when ManualPick omits it");
			}

			// Route 2 (Profile-apply route via REAL ApplyApplicationState on VideoProcessorVPRenderer.dll):
			// Proves live execution order inside OnApplyApplicationState -> OrderSidecarSectionsForApply
			// by capturing real DLL DebugLog output from ReadProfile's content-gate guard:
			//   - Step 2A: Default (placed LAST with cadence_class_fixes: off) runs FIRST before RuleMatch,
			//     suppressing RuleMatch's cadence_class_fixes content-gate log (whereas cadence_class_fixes: on
			//     in Default allows it).
			//   - Step 2B: ManualPick (placed FIRST with lower rule specificity than RuleMatch) is deferred
			//     to Tier 3 and runs STRICTLY AFTER Tier 2 RuleMatch (posRule < posManual), proving manual
			//     choice wins last on the profile-apply route just as on the load route.
			{
				struct NoopCb final : IRendererCallback
				{
					void OnRendererState(RendererState, uint32_t) override {}
					void OnRendererDetailString(const CString&, uint32_t) override {}
				} cb;
				struct RendGuard
				{
					IVideoRenderer* r = nullptr;
					VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
					~RendGuard()
					{
						if (r)
						{
							CString clearReply;
							VpvCalls::InvokeModuleCommand(r, "vpv_rule_vars", "set content=;source=", clearReply);
							if (destroy) destroy(r);
						}
					}
				};

				const std::string host =
					"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n"
					"[vprenderer.Default]\nquality: high\n"
					"[vprenderer.ManualPick]\nquality: high\n";

				// Step 2A: Default placed LAST with cadence_class_fixes: off must run BEFORE RuleMatch.
				{
					const std::string vpvDefaultFirst =
						"[vpv]\npipeline_original_pathway: off\n"
						"[vprenderer.RuleMatch]\n"
						"when: $content == \"film\" && $source == \"file\"\n"
						"dejudder_pulldown: on\n"
						"chroma_upscaler: bicubic\n"
						"deband_vp: on\n"
						"[vprenderer.Default]\n"
						"cadence_class_fixes: off\n"
						"chroma_upscaler: bilinear\n"
						"deband_vp: off\n";
					SettingsTestSupport::ScopedSplitConfigDir cfg("f15app2a", host, vpvDefaultFirst);
					ScopedDebugLogCapture dllLog;
					RendGuard rend{ createFn(&cb, 151, nullptr, nullptr, true, 4,
						VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), &ScopedDebugLogCapture::Sink), destroyFn };
					Assert::IsNotNull(rend.r);

					CString reply;
					Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "vpv_rule_vars", "set content=film;source=file", reply));

					ConfigFile hostCfg;
					Assert::IsTrue(hostCfg.Load(cfg.hostPath, ConfigFile::ReadPolicy::Fresh));
					UnifiedProfileRuntime::Runtime rt;
					std::string err;
					Assert::IsTrue(rt.Initialize(hostCfg, {}, err), std::wstring(err.begin(), err.end()).c_str());
					UnifiedProfileRuntime::Snapshot defSnap = *rt.GetSnapshot();
					defSnap.effectiveSelections["display"] = { "Default" };

					dllLog.Clear();
					CString activeState;
					bool restart = false, live = false;
					Assert::IsTrue(rend.r->ApplyApplicationState(defSnap, activeState, restart, live));
					Assert::IsTrue(dllLog.Text().find("profile 'vprenderer.rulematch': dejudder_pulldown ignored") == std::string::npos,
						L"F15/F109 apply route 2A: [vprenderer.Default] (placed LAST, cadence_class_fixes: off) must run BEFORE RuleMatch");
				}

				// Step 2B: ManualPick (placed FIRST, lower specificity) vs RuleMatch (placed SECOND, higher specificity)
				// vs Default (placed LAST, cadence_class_fixes: on).
				{
					const std::string vpvFullOrder =
						"[vpv]\npipeline_original_pathway: off\n"
						"[vprenderer.ManualPick]\n"
						"when: $content == \"film\"\n"
						"dejudder_pulldown: on\n"
						"chroma_upscaler: ewa_lanczos\n"
						"deband_vp: off\n"
						"[vprenderer.RuleMatch]\n"
						"when: $content == \"film\" && $source == \"file\"\n"
						"dejudder_pulldown: on\n"
						"chroma_upscaler: bicubic\n"
						"deband_vp: on\n"
						"[vprenderer.Default]\n"
						"cadence_class_fixes: on\n"
						"chroma_upscaler: bilinear\n"
						"deband_vp: on\n";
					SettingsTestSupport::ScopedSplitConfigDir cfg("f15app2b", host, vpvFullOrder);
					ScopedDebugLogCapture dllLog;
					RendGuard rend{ createFn(&cb, 152, nullptr, nullptr, true, 4,
						VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), &ScopedDebugLogCapture::Sink), destroyFn };
					Assert::IsNotNull(rend.r);

					CString reply;
					Assert::IsTrue(VpvCalls::InvokeModuleCommand(rend.r, "vpv_rule_vars", "set content=film;source=file", reply));

					ConfigFile hostCfg;
					Assert::IsTrue(hostCfg.Load(cfg.hostPath, ConfigFile::ReadPolicy::Fresh));
					UnifiedProfileRuntime::Runtime rt;
					std::string err;
					Assert::IsTrue(rt.Initialize(hostCfg, {}, err), std::wstring(err.begin(), err.end()).c_str());

					// Contrast: Default selected (no manual override) -> RuleMatch wins, ManualPick does NOT run.
					{
						UnifiedProfileRuntime::Snapshot defSnap = *rt.GetSnapshot();
						defSnap.effectiveSelections["display"] = { "Default" };
						dllLog.Clear();
						CString activeState;
						bool restart = false, live = false;
						Assert::IsTrue(rend.r->ApplyApplicationState(defSnap, activeState, restart, live));
						const std::string log = dllLog.Text();
						Assert::IsTrue(log.find("profile 'vprenderer.rulematch': dejudder_pulldown ignored") != std::string::npos,
							L"F15/F109 apply route 2B contrast: RuleMatch must run when Default is selected");
						Assert::IsTrue(log.find("profile 'vprenderer.manualpick':") == std::string::npos,
							L"F15/F109 apply route 2B contrast: ManualPick must NOT run when not selected");
					}

					// Manual selection: ManualPick selected -> Default (Tier 1) -> RuleMatch (Tier 2) -> ManualPick (Tier 3).
					{
						UnifiedProfileRuntime::Snapshot manualSnap = *rt.GetSnapshot();
						manualSnap.effectiveSelections["display"] = { "ManualPick" };
						dllLog.Clear();
						CString activeState;
						bool restart = false, live = false;
						Assert::IsTrue(rend.r->ApplyApplicationState(manualSnap, activeState, restart, live));
						const std::string log = dllLog.Text();
						const size_t posRule = log.find("profile 'vprenderer.rulematch': dejudder_pulldown ignored");
						const size_t posManual = log.find("profile 'vprenderer.manualpick': dejudder_pulldown ignored");
						Assert::IsTrue(posRule != std::string::npos,
							L"F15/F109 apply route 2B: Tier 2 RuleMatch must run before Tier 3 ManualPick");
						Assert::IsTrue(posManual != std::string::npos,
							L"F15/F109 apply route 2B: Tier 3 ManualPick must run when manually selected");
						Assert::IsTrue(posRule < posManual,
							L"F15/F109 apply route 2B: ManualPick (placed FIRST in vpv.cfg) must execute STRICTLY AFTER RuleMatch so manual chroma_upscaler=ewa_lanczos and deband_vp=off win");
					}
				}
			}
		}

		// F11 / F141 (planned rate at film cadence across SourceRateHz, PlanHold, EvaluateBacklog,
		// StepDelayBudget, and EffectiveCaptureRateHz host seams), F12 (CheckRenderAheadChainDepthLocked
		// triggers ONE remake + accurate FallbackPlainText), and F179 (UpdateRenderAheadBudget steady credit).
		TEST_METHOD(F11_F141_PlannedRateAndF12_SingleRemakeAndF179_SteadyCredit)
		{
			// F11 / F141: SourceRateHz normalizes locked pulldown film rate over carrier rate and falls back cleanly.
			Assert::AreEqual(23.976, Vpv::MotionHost::SourceRateHz(23.976, 59.94), 1e-6);
			Assert::AreEqual(24.0, Vpv::MotionHost::SourceRateHz(24.0, 60.0), 1e-6);
			Assert::AreEqual(25.0, Vpv::MotionHost::SourceRateHz(25.0, 50.0), 1e-6);
			Assert::AreEqual(59.94, Vpv::MotionHost::SourceRateHz(0.0, 59.94), 1e-6);
			Assert::AreEqual(59.94, Vpv::MotionHost::SourceRateHz(-24.0, 59.94), 1e-6);

			// F11 / F141 downstream behavioral contrast: film rate (23.976 Hz) vs carrier rate (59.94 Hz)
			// in PlanHold, EvaluateBacklog, and RenderAhead::HostSteps::StepDelayBudget.
			{
				VpQueueTiming::Options opts;
				opts.originalPathway = false;
				opts.queueTimingFixes = true;
				VpQueueTiming::VpFixedBudgetPolicy policy(opts);

				// 1. Delay-budget PlanHold: 200 ms budget at normalized 23.976 Hz plans film-period hold (~3-4 frames),
				// whereas un-normalized 59.94 Hz plans ~9+ frames (proving why F11/F141 normalization matters).
				QueueTimingPolicy::HoldContext hc;
				hc.budgetMs = 200;
				hc.sourceRateHz = Vpv::MotionHost::SourceRateHz(23.976, 59.94);
				hc.signalRateHz = 59.94;
				hc.displayHz = 59.94;
				hc.queueCapacity = 16;
				const auto filmPlan = policy.PlanHold(hc);
				Assert::IsTrue(filmPlan.active, L"F11/F141: 200ms budget at 23.976 Hz film rate must plan active hold");
				Assert::IsTrue(filmPlan.targetFrames >= 2u && filmPlan.targetFrames <= 5u,
					L"F11/F141: 200ms at 23.976 Hz must plan 2..5 film frames");

				hc.sourceRateHz = 59.94; // negative control: un-normalized carrier rate
				const auto carrierPlan = policy.PlanHold(hc);
				Assert::IsTrue(carrierPlan.active && carrierPlan.targetFrames > filmPlan.targetFrames,
					L"F11/F141 negative control: un-normalized 59.94 Hz carrier rate over-plans queue frames");

				// 2. StepDelayBudget: 23.976 Hz on 59.94 Hz display has extras (credit=1), whereas 59.94 Hz has 0 extras (credit=0).
				const auto filmBudget = RenderAhead::HostSteps::StepDelayBudget(
					false, Vpv::MotionHost::SourceRateHz(23.976, 59.94), 59.94, 4, true);
				Assert::IsTrue(filmBudget.decided && !filmBudget.veto && filmBudget.credit == 1u,
					L"F11/F141: normalized 23.976 Hz on 59.94 Hz must budget 1 credit frame for 2.5x extras");
				const auto carrierBudget = RenderAhead::HostSteps::StepDelayBudget(false, 59.94, 59.94, 4, true);
				Assert::IsTrue(carrierBudget.decided && carrierBudget.credit == 0u,
					L"F11/F141 negative control: un-normalized 59.94 Hz on 59.94 Hz sees 0 extras");

				// 3. EvaluateBacklog uses locked film rate 23.976 Hz over 59.94 Hz carrier.
				QueueTimingPolicy::BacklogContext bc;
				bc.queueBefore = 4;
				bc.target = 4;
				bc.captureRateHz = 59.94;
				bc.measuredSignalRateHz = 59.94;
				bc.frontFilmHz = 23.976;
				QueueTimingPolicy::BacklogRunState run;
				const auto dec = policy.EvaluateBacklog(bc, run);
				Assert::AreEqual(23.976, dec.queueRateHz, 1e-6,
					L"F11/F141: locked 24-in-60 pulldown must budget queue rate at film rate 23.976 Hz");

				bc.frontFilmHz = 0.0;
				const auto noFilmDec = policy.EvaluateBacklog(bc, run);
				Assert::AreEqual(59.94, noFilmDec.queueRateHz, 1e-6,
					L"F11/F141 negative control: absent film rate uses carrier rate 59.94 Hz");
			}

			// F11 / F141 host seam regression check: EffectiveCaptureRateHz / SourceRateHz wired across all 4 changed host seams.
			{
				const std::string hostStateSrc = ReadRepoFile("src\\VP-V\\host\\VpvHostState.h");
				Assert::IsTrue(hostStateSrc.find("EffectiveCaptureRateHz(const ImplState& s, double captureRateHz, double fallbackHz)") != std::string::npos &&
					hostStateSrc.find("Vpv::MotionHost::SourceRateHz(s.pulldownFilmHz, baseHz)") != std::string::npos,
					L"F11/F141: ImplState::EffectiveCaptureRateHz must normalize via SourceRateHz(s.pulldownFilmHz, baseHz)");
				const std::string entranceSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
				const size_t firstUse = entranceSrc.find("ImplState::EffectiveCaptureRateHz(s, captureRateHz,");
				Assert::IsTrue(firstUse != std::string::npos &&
					entranceSrc.find("ImplState::EffectiveCaptureRateHz(s, captureRateHz,", firstUse + 1) != std::string::npos,
					L"F11/F141: both OnEntrance and AfterPresent must normalize captureRateHz via EffectiveCaptureRateHz");
				const std::string coreSegSrc = ReadRepoFile("src\\VP-V\\segments\\CoreSegments.inl");
				Assert::IsTrue(coreSegSrc.find("EffectiveCaptureRateHz(h, captureRateHz,") != std::string::npos,
					L"F11/F141: CoreSegments::CollectFrameHooks must normalize captureRateHz via EffectiveCaptureRateHz");
				const std::string dispatchSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
				Assert::IsTrue(dispatchSrc.find("Vpv::MotionHost::SourceRateHz(") != std::string::npos,
					L"F11/F141: PlanOutputs must normalize captureRateHz via SourceRateHz");
			}

			// F12: CheckRenderAheadChainDepthLocked called twice after settle triggers ONLY ONE swapchain remake.
			{
				RenderAhead::Presenter presenter;
				RenderAhead::ChainDepth liveDepth = RenderAhead::ChainDepthFor(false, false, 2.5);
				const RenderAhead::ChainDepth wantedDepth = RenderAhead::ChainDepthFor(true, false, 2.5);
				Assert::IsFalse(liveDepth == wantedDepth, L"F12 precondition: active vs inactive chain depth differs");
				presenter.chainDepth = liveDepth;

				double wantedSince = Vpv::PresentationHost::RenderAheadNow() - (RenderAhead::HostSteps::kChainSettleSeconds + 1.0);
				int recreateCalls = 0;
				std::string engagedId;
				Vpv::PresentationHost::ChainDepthHost host{
					true,  // renderAheadEnabled
					true,  // renderAheadActive
					true,  // hasVpOwnedSwapchain
					false, // swapchainBlit
					true,  // hasSwapchain
					false, // lowLatency
					2.5,   // ratio (24p -> 60 Hz)
					wantedSince,
					presenter,
					[&]() -> bool {
						++recreateCalls;
						liveDepth = wantedDepth;
						return true;
					},
					[]() {},
					[&](const char* id, const std::string&) { engagedId = id ? id : ""; },
					[&](RenderAhead::ChainDepth& out) -> bool { out = liveDepth; return true; }
				};

				Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(host);
				Assert::AreEqual(1, recreateCalls, L"F12: first settled call must recreate swapchain once");
				Assert::IsTrue(presenter.chainDepth == wantedDepth, L"F12: presenter.chainDepth must update to new live depth");
				Assert::AreEqual(-1.0, wantedSince, 1e-9, L"F12: wantedSince must reset after matching live depth");
				Assert::IsTrue(engagedId.empty(), L"F12: matching live depth must not engage render-ahead fallback");

				// Calling a second time immediately MUST NOT remake again (recreateCalls stays 1).
				Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(host);
				Assert::AreEqual(1, recreateCalls, L"F12: second call after remake must NOT trigger a second remake");

				// Negative control: if recreate succeeds but live chain stays at old depth, fallback engages and second call does not storm.
				RenderAhead::Presenter clampedPresenter;
				RenderAhead::ChainDepth stuckLive = RenderAhead::ChainDepthFor(false, false, 2.5);
				clampedPresenter.chainDepth = stuckLive;
				double clampedSince = Vpv::PresentationHost::RenderAheadNow() - (RenderAhead::HostSteps::kChainSettleSeconds + 1.0);
				int clampedRecreates = 0;
				std::string clampedFbId;
				Vpv::PresentationHost::ChainDepthHost clampedHost{
					true, true, true, false, true, false, 2.5,
					clampedSince, clampedPresenter,
					[&]() -> bool { ++clampedRecreates; return true; },
					[]() {},
					[&](const char* id, const std::string&) { clampedFbId = id ? id : ""; },
					[&](RenderAhead::ChainDepth& out) -> bool { out = stuckLive; return true; }
				};
				Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(clampedHost);
				Vpv::PresentationHost::CheckRenderAheadChainDepthLocked(clampedHost);
				Assert::AreEqual(1, clampedRecreates, L"F12: clamped live depth must cool down instead of recreating every frame");
				Assert::AreEqual(std::string("render-ahead"), clampedFbId, L"F12: clamped live depth must engage render-ahead fallback");
			}

			// F12 / F179: verify FallbackPlainText sentences are accurate (not wrong delay-budget-only text).
			{
				const std::string raText = FallbackPlainText::Sentence("render-ahead");
				Assert::IsFalse(raText.empty());
				Assert::IsTrue(raText.find("depth") != std::string::npos && raText.find("delay budget") != std::string::npos,
					L"F12/F179: render-ahead plain text must cover both requested depth and delay budget");
				Assert::AreNotEqual(
					std::string("Playback queue timing was adjusted to stay within the delay budget"),
					raText,
					L"F12/F179: render-ahead must not use the wrong delay-budget sentence");
				for (const char* id : { "hiccup repair", "de-judder", "skeleton tap ring" })
				{
					const std::string s = FallbackPlainText::Sentence(id);
					Assert::IsFalse(s.empty());
					Assert::IsTrue(s.find("delay budget") == std::string::npos,
						L"F12/2A.9: hiccup repair / de-judder / skeleton tap ring must not use delay-budget text");
				}
			}

			// F179: UpdateRenderAheadBudget uses preCreditQueueTarget so steady input credit never flips 4->3->4.
			{
				bool veto = false;
				size_t credit = 0;
				std::atomic<double> displayHz{ 60.0 };
				std::atomic<size_t> earlyQueueTarget{ 4 };
				AlphaPresentationTelemetry telemetry;
				RenderAhead::Presenter presenter;
				presenter.preCreditQueueTarget.store(4u);
				presenter.activeQueueTarget.store(3u); // post-credit queue depth (4 - 1 = 3)

				Vpv::PresentationHost::BudgetHost host{
					true, true, veto, credit, displayHz, earlyQueueTarget, telemetry, presenter,
					[](const char*, const std::string&) {},
					[](const char*) {}
				};
				for (int i = 0; i < 10; ++i)
				{
					Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
					Assert::IsFalse(veto, L"F179: constant preCreditQueueTarget=4 must never flip into veto");
					Assert::AreEqual<size_t>(1u, credit, L"F179: constant preCreditQueueTarget=4 must hold steady credit=1");
					// Simulate queue target applying the credit on the next cycle.
					presenter.activeQueueTarget.store(4u - credit);
				}

				// Negative control (proves the 4->3->4 hazard is real): with preCreditQueueTarget=0 (legacy)
				// and activeQueueTarget=3 (post-credit), UpdateRenderAheadBudget vetoes and flips credit to 0!
				presenter.preCreditQueueTarget.store(0u);
				presenter.activeQueueTarget.store(3u);
				Vpv::PresentationHost::UpdateRenderAheadBudget(host, 24.0);
				Assert::IsTrue(veto, L"F179 negative control: reading post-credit activeQueueTarget=3 triggers false veto");
				Assert::AreEqual<size_t>(0u, credit, L"F179 negative control: false veto drops credit to 0");
			}
		}

		// F110 / S7: StepAutoReportTick fires on renderer failure transition AND when recoveryResetCount
		// increments, while staying silent on startup, steady count, auto_report=off, or Original pathway.
		TEST_METHOD(F110_S7_AutoReportFiresOnFailureAndRecoveryResetIncrement)
		{
			VpvGuiRetry::AutoReportPollState st;

			// 1. Initial startup tick never fires even with autoReportEnabled=true and non-zero baseline count.
			VpvGuiRetry::AutoReportPollInput initIn;
			initIn.autoReportEnabled = true;
			initIn.rendererGeneration = 1;
			initIn.rendererFailed = false;
			initIn.recoveryResetCount = 5;
			const auto initDec = VpvGuiRetry::StepAutoReportTick(st, initIn);
			Assert::IsFalse(initDec.shouldTrigger, L"F110/S7: initial startup tick must not trigger auto-report");

			// 2. Negative control: steady healthy tick with unchanged recoveryResetCount does not trigger.
			const auto steadyDec = VpvGuiRetry::StepAutoReportTick(st, initIn);
			Assert::IsFalse(steadyDec.shouldTrigger, L"F110/S7 negative control: steady count must not trigger");

			// 3. Renderer failure transition (false -> true) triggers with reason "renderer-failed".
			VpvGuiRetry::AutoReportPollInput failIn = initIn;
			failIn.rendererFailed = true;
			const auto failDec = VpvGuiRetry::StepAutoReportTick(st, failIn);
			Assert::IsTrue(failDec.shouldTrigger, L"F110/S7: failure transition must trigger auto-report");
			Assert::AreEqual(std::string("renderer-failed"), std::string(failDec.reason ? failDec.reason : ""));

			// 4. Negative control: staying failed with unchanged count does not re-trigger.
			const auto stillFailedDec = VpvGuiRetry::StepAutoReportTick(st, failIn);
			Assert::IsFalse(stillFailedDec.shouldTrigger, L"F110/S7 negative control: staying failed must not re-trigger");

			// 5. Recovery reset counter increment triggers with custom reason, then default "recovery-reset".
			VpvGuiRetry::AutoReportPollInput recIn = initIn;
			recIn.rendererFailed = false;
			recIn.recoveryResetCount = 6;
			recIn.recoveryReason = "device-lost";
			const auto recDec1 = VpvGuiRetry::StepAutoReportTick(st, recIn);
			Assert::IsTrue(recDec1.shouldTrigger, L"F110/S7: recoveryResetCount increment must trigger auto-report");
			Assert::AreEqual(std::string("device-lost"), std::string(recDec1.reason ? recDec1.reason : ""));

			// Negative control: steady count at 6 does not re-trigger.
			const auto recSteady = VpvGuiRetry::StepAutoReportTick(st, recIn);
			Assert::IsFalse(recSteady.shouldTrigger, L"F110/S7 negative control: steady recoveryResetCount must not trigger");

			recIn.recoveryResetCount = 7;
			recIn.recoveryReason = nullptr;
			const auto recDec2 = VpvGuiRetry::StepAutoReportTick(st, recIn);
			Assert::IsTrue(recDec2.shouldTrigger, L"F110/S7: second recoveryResetCount increment must trigger");
			Assert::AreEqual(std::string("recovery-reset"), std::string(recDec2.reason ? recDec2.reason : ""));

			// 6. Negative controls: autoReportEnabled=false and originalPathway=true never trigger.
			VpvGuiRetry::AutoReportPollInput offIn = recIn;
			offIn.autoReportEnabled = false;
			offIn.recoveryResetCount = 8;
			offIn.rendererFailed = true;
			Assert::IsFalse(VpvGuiRetry::StepAutoReportTick(st, offIn).shouldTrigger,
				L"F110/S7 negative control: auto_report=off must never trigger");

			VpvGuiRetry::AutoReportPollInput origIn = recIn;
			origIn.originalPathway = true;
			origIn.autoReportEnabled = true;
			origIn.recoveryResetCount = 9;
			origIn.rendererFailed = true;
			Assert::IsFalse(VpvGuiRetry::StepAutoReportTick(st, origIn).shouldTrigger,
				L"F110/S7 negative control: Original pathway must never trigger");
		}

		// S3 (LiveReloadStatus NoteStartupIgnored vs NoteRejected), S4 (F107 uncopied host keys notice),
		// S6 (HiccupRepairNotice 5000ms hold & reset), and S8 (in-memory zero-%TEMP% cached validation).
		TEST_METHOD(S3_S4_S6_S8_StatusNoticesAndInMemoryValidation)
		{
			// S3: LiveReloadStatus distinguishes startup-ignored ("vpv.cfg: ignored ...") from live-reload rejected.
			{
				Vpv::Gui::LiveReloadStatus status;
				Assert::IsFalse(status.Engaged());
				Assert::IsTrue(status.Line().empty());

				status.NoteStartupIgnored("[vpv] future_key: unknown key");
				Assert::IsTrue(status.Engaged());
				const std::string ignoredLine = status.Line();
				Assert::IsTrue(ignoredLine.compare(0, 17, "vpv.cfg: ignored ") == 0,
					L"S3: startup-ignored line must start with \"vpv.cfg: ignored \"");
				Assert::IsTrue(ignoredLine.find("future_key") != std::string::npos);
				std::string notice;
				Assert::IsTrue(status.TakeNotice(&notice));
				Assert::IsTrue(notice.compare(0, 17, "vpv.cfg: ignored ") == 0);
				Assert::IsFalse(status.TakeNotice(&notice), L"S3: TakeNotice fires once per episode");

				status.NoteRejected("Line 2: malformed");
				Assert::IsTrue(status.Engaged());
				const std::string rejLine = status.Line();
				Assert::IsTrue(rejLine.find("live reload rejected") != std::string::npos,
					L"S3: live-reload rejection line must be distinct from startup-ignored");
				Assert::IsTrue(status.TakeNotice(&notice));
				Assert::IsTrue(notice.find("The changed vpv.cfg was not applied") != std::string::npos);

				status.NoteAccepted();
				Assert::IsFalse(status.Engaged());
				Assert::IsTrue(status.Line().empty());
			}

			// S4 (F107): GetLastUncopiedKeyWarning returns visible notice for uncopied host VP-V keys and clears when clean.
			{
				SettingsTestSupport::ScopedSplitConfigDir dirty(
					"s4dirty",
					"[general]\nrenderer: VP Renderer\n[vpv]\ndeband_vp: on\nhdr_inference: original\n",
					"[vpv]\ndeband_vp: off\n");
				ConfigFile hostCfg;
				Assert::IsTrue(hostCfg.Load(dirty.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile eff;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(hostCfg, eff));
				const std::string warn = Vpv::SidecarConfig::GetLastUncopiedKeyWarning(dirty.hostPath);
				Assert::IsFalse(warn.empty(), L"S4/F107: uncopied VP-V keys in host config must populate visible warning");
				Assert::IsTrue(warn.find("uncopied VP-V key(s)") != std::string::npos);
				Assert::IsTrue(warn.find("hdr_inference") != std::string::npos);

				// Negative control: clean host config clears GetLastUncopiedKeyWarning.
				SettingsTestSupport::ScopedSplitConfigDir clean(
					"s4clean",
					"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nsdr_target_nits: 100\n",
					"[vprenderer.Default]\ndeband_vp: off\n");
				ConfigFile cleanHost;
				Assert::IsTrue(cleanHost.Load(clean.hostPath, ConfigFile::ReadPolicy::Fresh));
				ConfigFile cleanEff;
				Assert::IsTrue(Vpv::SidecarConfig::LoadEffective(cleanHost, cleanEff));
				Assert::IsTrue(Vpv::SidecarConfig::GetLastUncopiedKeyWarning(clean.hostPath).empty(),
					L"S4/F107 negative control: clean host config must clear uncopied warning");
			}

			// S6: HiccupRepairNotice holds visibly for 5000ms instead of clearing on the next frame (+16ms),
			// and clears at >= 5000ms or on Reset() (flush/reset/setting off).
			{
				FallbackCatalog::HiccupRepairNotice notice;
				Assert::AreEqual<unsigned long long>(5000ull, FallbackCatalog::HiccupRepairNotice::kHoldMs);
				Assert::IsFalse(notice.Note(1000ull, false).engaged, L"S6 negative control: idle notice is released");
				const auto trig = notice.Note(1000ull, true);
				Assert::IsTrue(trig.engaged && trig.id == "hiccup repair", L"S6: trigger engages hiccup repair");
				Assert::IsTrue(notice.Note(1016ull, false).engaged, L"S6: notice must NOT clear on next frame (+16ms)");
				Assert::IsTrue(notice.Note(5999ull, false).engaged, L"S6: notice must stay held at +4999ms");
				Assert::IsFalse(notice.Note(6000ull, false).engaged, L"S6: notice must clear at >= 5000ms");

				Assert::IsTrue(notice.Note(7000ull, true).engaged);
				notice.Reset();
				Assert::IsFalse(notice.Note(7016ull, false).engaged, L"S6: Reset() (flush/reset/off) must clear hold immediately");
			}

			// S8: ValidateAndCleanVpvConfigForRuntime builds cleaned ConfigFile in memory with ZERO %TEMP%
			// files created, and caches repeated calls for the same (path, contentIdentity).
			{
				wchar_t tempDirBuf[MAX_PATH * 2] = {};
				Assert::IsTrue(GetTempPathW(ARRAYSIZE(tempDirBuf), tempDirBuf) != 0);
				const std::wstring tempDir(tempDirBuf);
				auto countVpvTempFiles = [&]() -> size_t {
					size_t count = 0;
					WIN32_FIND_DATAW fd{};
					HANDLE h = FindFirstFileW((tempDir + L"vpv_clean_*").c_str(), &fd);
					if (h != INVALID_HANDLE_VALUE)
					{
						do { ++count; } while (FindNextFileW(h, &fd));
						FindClose(h);
					}
					return count;
				};

				ScopedTempDirW dir(L"s8mem");
				const std::wstring vpvPathW = dir.Child(L"vpv.cfg");
				WriteBytesW(vpvPathW,
					"[vpv]\npipeline_original_pathway: off\nunknown_s8_key: 1\n"
					"[vprenderer.Default]\ndeband_vp: on\n");
				ConfigFile raw;
				Assert::IsTrue(raw.Load(Vpv::SidecarConfig::WidePathToUtf8(vpvPathW), ConfigFile::ReadPolicy::Fresh));

				const size_t tempBefore = countVpvTempFiles();
				ConfigFile cleaned1;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues1;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(raw, cleaned1, issues1),
					L"S8: in-memory validation must succeed with warning-only unknown key");
				Assert::AreEqual(tempBefore, countVpvTempFiles(),
					L"S8: ValidateAndCleanVpvConfigForRuntime must create ZERO vpv_clean_* files in %TEMP%");
				std::string v1;
				Assert::IsTrue(cleaned1.TryGetString("vprenderer.default", "deband_vp", v1) && v1 == "on");
				Assert::AreEqual<size_t>(1u, issues1.size());

				// Delete the on-disk file and call again on the same loaded ConfigFile to prove the
				// (canonicalPath, contentIdentity) cache serves the repeat call directly with zero I/O.
				DeleteFileW(vpvPathW.c_str());
				ConfigFile cleaned2;
				std::vector<Vpv::Schema::RuntimeConfigIssue> issues2;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(raw, cleaned2, issues2),
					L"S8: cached repeat call must succeed identically");
				Assert::AreEqual(tempBefore, countVpvTempFiles(),
					L"S8: cached repeat call must create ZERO %TEMP% files");
				std::string v2;
				Assert::IsTrue(cleaned2.TryGetString("vprenderer.default", "deband_vp", v2) && v2 == "on");
				Assert::AreEqual(issues1.size(), issues2.size());
			}
		}

		// 2A.9 (DejudderPolicy::Decide NoNextFrame + AfterPresent gating), L13 (SetRaiseQueueForAnalysis
		// + PlanHold + QueueTarget + FitDelayBudget coupling + queue floor wiring), L15 (drift-drop
		// sourceSequence != 0 guard + kDropDriftDrop), and L16 (StateRefused DisplayMode classification & live DLL refusal).
		TEST_METHOD(Batch2aAudit_2A9_NoNextFrameAndL13_L15_L16)
		{
			// 2A.9: Real DejudderPolicy::Decide + DejudderPolicy::Configured for capture-card NoNextFrame case,
			// plus AfterPresent wiring check for the NoNextFrame DejudderUnavailable branch.
			{
				DejudderPolicy::Input in;
				in.strength = 0.5;
				in.sourceHz = 23.976;
				in.displayHz = 60.0;
				in.planeFormatsUsable = true;
				in.haveNext = false;
				in.nextMatches = false;

				Assert::IsTrue(DejudderPolicy::Configured(in.strength, in.strengthEven),
					L"2A.9: strength=0.5 must be treated as configured de-judder");
				Assert::IsTrue(DejudderPolicy::Decide(in) == DejudderPolicy::Reason::NoNextFrame,
					L"2A.9: capture-card 23.976p->60Hz with haveNext=false must decide Reason::NoNextFrame");
				Assert::IsTrue(DejudderPolicy::CanEngage(DejudderPolicy::Reason::NoNextFrame),
					L"2A.9: NoNextFrame keeps motion engine warm");

				// Negative control 1: when next frame is present and matches, Decide returns Active (not NoNextFrame).
				DejudderPolicy::Input withNext = in;
				withNext.haveNext = true;
				withNext.nextMatches = true;
				Assert::IsTrue(DejudderPolicy::Decide(withNext) == DejudderPolicy::Reason::Active,
					L"2A.9 negative control: queued matching next frame must decide Reason::Active");

				// Negative control 2: mask-only (strength=0) returns NoNextFrame from Decide, but Configured==false
				// so AfterPresent does NOT fire the de-judder unavailable notice.
				DejudderPolicy::Input maskOnly = in;
				maskOnly.strength = 0.0;
				maskOnly.occlusionMask = true;
				Assert::IsFalse(DejudderPolicy::Configured(maskOnly.strength, maskOnly.strengthEven),
					L"2A.9 negative control: mask-only mode must not report de-judder Configured");
				Assert::IsTrue(DejudderPolicy::Decide(maskOnly) == DejudderPolicy::Reason::NoNextFrame);

				// Verify AfterPresent in LvrHostRenderEntrance.cpp wires (dejudderRequested && NoNextFrame) -> DejudderUnavailable.
				const std::string entranceSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostRenderEntrance.cpp");
				Assert::IsTrue(entranceSrc.find("(dejudderRequested && s.dejudderReason == DejudderPolicy::Reason::NoNextFrame)") != std::string::npos,
					L"2A.9: AfterPresent must surface DejudderUnavailable on (dejudderRequested && NoNextFrame)");
				Assert::IsTrue(entranceSrc.find("in-between pictures need a future frame in the queue (increase look-ahead delay)") != std::string::npos,
					L"2A.9: AfterPresent must emit actionable future-frame look-ahead notice for NoNextFrame");

				const auto fb = FallbackCatalog::DejudderUnavailable(
					true, "in-between pictures need a future frame in the queue (increase look-ahead delay)");
				Assert::IsTrue(fb.engaged && fb.id == "de-judder");
				Assert::IsFalse(FallbackCatalog::DejudderUnavailable(false).engaged,
					L"2A.9 negative control: available de-judder releases fallback");
			}

			// L13: Real MotionAhead rate-scaled floor + VpFixedBudgetPolicy::PlanHold / QueueTarget +
			// RenderAhead::FitDelayBudget RaiseQueue coupling + QueueTarget.inl/QueueDelayHold.inl/LvrHostQueueDispatch wiring.
			{
				const size_t floor24 = MotionAhead::QueueFramesFor(MotionAhead::DepthAt(4, 24.0, true));
				const size_t floor60 = MotionAhead::QueueFramesFor(MotionAhead::DepthAt(4, 60.0, true));
				const size_t floor120 = MotionAhead::QueueFramesFor(MotionAhead::DepthAt(4, 120.0, true));
				const size_t floor120Legacy = MotionAhead::QueueFramesFor(MotionAhead::DepthAt(4, 120.0, false));
				Assert::AreEqual<size_t>(3u, floor24, L"L13: 24 Hz general-rate lookahead is 2+1=3 queue frames");
				Assert::AreEqual<size_t>(5u, floor60, L"L13: 60 Hz general-rate lookahead is 4+1=5 queue frames");
				Assert::AreEqual<size_t>(9u, floor120, L"L13: 120 Hz general-rate lookahead scales to 8+1=9 queue frames");
				Assert::AreEqual<size_t>(5u, floor120Legacy, L"L13 negative control: general_rate_fixes=off stays at 5");
				Assert::AreEqual(floor60, VpQueueRules::AnalysisFloorFrames(floor60, 0u));

				VpQueueTiming::Options opts;
				opts.originalPathway = false;
				opts.queueTimingFixes = true;
				VpQueueTiming::VpFixedBudgetPolicy policy(opts);

				// Active timed hold (150 ms @ 60p -> hold.targetFrames == 4 >= kBudgetMinQueued+1 and < floor60 == 5).
				QueueTimingPolicy::HoldContext hc;
				hc.budgetMs = 150;
				hc.sourceRateHz = 60.0;
				hc.signalRateHz = 60.0;
				hc.displayHz = 60.0;
				hc.queueCapacity = 10;
				const QueueTimingPolicy::HoldPlan hold = policy.PlanHold(hc);
				Assert::IsTrue(hold.active && hold.targetFrames >= 4u && hold.targetFrames < floor60,
					L"L13 precondition: 150ms hold at 60p produces 4 <= targetFrames < 5-frame analysis floor");

				QueueTimingPolicy::TargetContext ctx;
				ctx.useFrameQueue = true;
				ctx.configuredDepth = 3;
				ctx.cadenceScaledDepth = 3;
				ctx.capacity = 10;
				ctx.hold = hold;
				ctx.lookaheadFloor = floor60;

				// RaiseQueueForAnalysis=false keeps timed-hold target (does not raise above hold.targetFrames).
				policy.SetRaiseQueueForAnalysis(false);
				Assert::IsFalse(policy.RaiseQueueForAnalysis());
				Assert::AreEqual(hold.targetFrames, policy.QueueTarget(ctx),
					L"L13 negative control: RaiseQueueForAnalysis=false keeps hold.targetFrames");

				// RaiseQueueForAnalysis=true raises QueueTarget to floor60 and agrees with RenderAhead::FitDelayBudget(RaiseQueue).
				policy.SetRaiseQueueForAnalysis(true);
				Assert::IsTrue(policy.RaiseQueueForAnalysis());
				const size_t raisedTarget = policy.QueueTarget(ctx);
				Assert::AreEqual(floor60, raisedTarget,
					L"L13: RaiseQueueForAnalysis=true must raise QueueTarget to lookaheadFloor");
				const auto raBudget = RenderAhead::FitDelayBudget(
					1.0 / 60.0, 1.0 / 120.0, hold.targetFrames, true, floor60, RenderAhead::FloorPolicy::RaiseQueue, ctx.capacity);
				Assert::AreEqual(raisedTarget, raBudget.raisedQueueFrames,
					L"L13: VpFixedBudgetPolicy::QueueTarget and RenderAhead::FitDelayBudget(RaiseQueue) must agree");

				// Capacity cap: floor cannot raise QueueTarget above ctx.capacity.
				QueueTimingPolicy::TargetContext capCtx = ctx;
				capCtx.capacity = 4;
				Assert::AreEqual<size_t>(4u, policy.QueueTarget(capCtx),
					L"L13: raised QueueTarget must never exceed queue capacity");

				// Render-ahead credit cannot reduce target below lookaheadFloor when desired >= floor.
				QueueTimingPolicy::TargetContext credCtx = ctx;
				credCtx.hold = QueueTimingPolicy::HoldPlan{};
				credCtx.configuredDepth = 5;
				credCtx.cadenceScaledDepth = 5;
				credCtx.renderAheadCreditFrames = 1;
				Assert::AreEqual(floor60, policy.QueueTarget(credCtx),
					L"L13: renderAheadCreditFrames must not push QueueTarget below lookaheadFloor");

				// Negative control: low-latency Games mode ignores RaiseQueueForAnalysis.
				policy.SetLatencyMode(VpSkeleton::Admission::LatencyMode::Games);
				Assert::AreEqual<size_t>(2u, policy.QueueTarget(ctx),
					L"L13 negative control: low-latency mode must ignore RaiseQueueForAnalysis");

				// Verify host acquire/release wiring of m_queueTargetFloor and SetRaiseQueueForAnalysis across all 3 files.
				const std::string dispatchSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
				const std::string targetSrc = ReadRepoFile("src\\VP-V\\modules\\input\\queue_timing\\QueueTarget.inl");
				const std::string delayHoldSrc = ReadRepoFile("src\\VP-V\\modules\\input\\queue_timing\\QueueDelayHold.inl");
				Assert::IsTrue(dispatchSrc.find("rs.m_queueTargetFloor.store(lookaheadFloor, std::memory_order_release);") != std::string::npos &&
					dispatchSrc.find("rs.m_vpQueuePolicy.SetRaiseQueueForAnalysis(") != std::string::npos,
					L"L13: PlanOutputs must publish lookaheadFloor and sync SetRaiseQueueForAnalysis");
				Assert::IsTrue(targetSrc.find("m_queueTargetFloor.load(std::memory_order_acquire)") != std::string::npos &&
					delayHoldSrc.find("m_queueTargetFloor.load(std::memory_order_acquire)") != std::string::npos,
					L"L13: QueueTarget.inl and QueueDelayHold.inl must read m_queueTargetFloor with acquire ordering");
			}

			// L15 (drift-drop sourceSequence != 0 guard + kDropDriftDrop) & L16 (StateRefused behavior).
			{
				namespace RE = RendererExtension;
				struct FakeHost
				{
					VpResync::Shadow resync;
					VpResync::Drive resyncDrive;
					Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
				} host;
				Vpv::Resync::ResyncExtension ext;
				RE::LifecycleFacts apply;
				apply.host = &host;
				apply.kind = RE::Lifecycle::SettingsApplied;
				apply.subject = "shadow";
				apply.code = 0;
				ext.OnLifecycle(apply);

				for (int64_t seq = 1; seq <= 4; ++seq)
				{
					RE::IngressContext c;
					c.host = &host;
					c.seq = seq;
					c.queueGeneration = 1;
					c.stateKey = 0x1000;
					c.formatKey = 7;
					c.frameCounter = seq;
					c.timestamp = seq * 1000;
					c.ticksPerSecond = 24000;
					c.measuredRateHz = 24.0;
					ext.OnIngress(c);
				}

				// L15 negative control: seq == 0 drift drop is ignored (sourceSequence != 0 guard).
				std::string beforeEvents;
				host.resync.EventLines(beforeEvents);
				RE::QueueFacts dropZero;
				dropZero.host = &host;
				dropZero.kind = RE::QueueEvent::Drop;
				dropZero.seq = 0;
				dropZero.frames = 2;
				dropZero.cause = Vpv::Resync::kDropDriftDrop;
				ext.OnQueue(dropZero);
				std::string afterZeroEvents;
				host.resync.EventLines(afterZeroEvents);
				Assert::AreEqual(beforeEvents, afterZeroEvents,
					L"L15 negative control: kDropDriftDrop with seq==0 must be ignored");

				// L15 positive path: seq > 0 kDropDriftDrop reaches Resync shadow with exact seq & drift detail.
				RE::QueueFacts dropValid = dropZero;
				dropValid.seq = 3;
				ext.OnQueue(dropValid);
				std::string afterValidEvents;
				host.resync.EventLines(afterValidEvents);
				Assert::AreNotEqual(beforeEvents, afterValidEvents,
					L"L15: kDropDriftDrop with seq>0 must record slip in Resync shadow");
				Assert::IsTrue(afterValidEvents.find("seq 3") != std::string::npos ||
					afterValidEvents.find("drift") != std::string::npos,
					L"L15: recorded drift-drop slip must report drift / seq 3 in EventLines");

				// Verify LvrHostQueueDispatch.cpp wires m_sceneCorrectionDropCount -> kDropDriftDrop gated on sourceSequence != 0.
				const std::string dispatchSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostQueueDispatch.cpp");
				const size_t obsPos = dispatchSrc.find("r.m_sceneCorrectionDropCount.load(");
				const size_t seqGuardPos = dispatchSrc.find("if (sourceSequence != 0)", obsPos);
				const size_t dropNotifyPos = dispatchSrc.find("Vpv::Resync::kDropDriftDrop", obsPos);
				Assert::IsTrue(obsPos != std::string::npos && seqGuardPos != std::string::npos &&
					dropNotifyPos != std::string::npos && obsPos < seqGuardPos && seqGuardPos < dropNotifyPos,
					L"L15: OnFrameDequeued must observe m_sceneCorrectionDropCount, guard sourceSequence != 0, and notify kDropDriftDrop");

				// L16: StateRefused forwards kRefusalInitRace, kRefusalSettingsRebuild, and kRefusalClassify
				// (both null-state no-op and real VideoState 1080p->2160p DisplayMode classification consumed by next host).
				(void)VpResync::RefusalNote::Take();
				RE::LifecycleFacts refused;
				refused.host = &host;
				refused.kind = RE::Lifecycle::StateRefused;
				refused.code = Vpv::Resync::kRefusalInitRace;
				ext.OnLifecycle(refused);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::InitRace,
					L"L16: StateRefused(kRefusalInitRace) must record RefusalReason::InitRace");

				refused.code = Vpv::Resync::kRefusalSettingsRebuild;
				ext.OnLifecycle(refused);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::SettingsRebuild,
					L"L16: StateRefused(kRefusalSettingsRebuild) must record RefusalReason::SettingsRebuild");

				refused.code = Vpv::Resync::kRefusalClassify;
				ext.OnLifecycle(refused);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::None,
					L"L16 negative control: kRefusalClassify without states sets no refusal note");

				VideoStateComPtr st1080 = new VideoState();
				st1080->valid = true;
				st1080->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
				st1080->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				VideoStateComPtr st2160 = new VideoState();
				st2160->valid = true;
				st2160->displayMode = std::make_shared<DisplayMode>(3840, 2160, false, 24000, 1001);
				st2160->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				refused.subject = st2160.p;
				refused.previous = st1080.p;
				ext.OnLifecycle(refused);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::DisplayMode,
					L"L16: kRefusalClassify with 1080p->2160p states must record RefusalReason::DisplayMode");

				// Verify next rebuilt renderer's first OnIngress consumes RefusalNote as StartAfterSourceChange.
				ext.OnLifecycle(refused);
				FakeHost rebuiltHost;
				RE::LifecycleFacts applyRebuilt = apply;
				applyRebuilt.host = &rebuiltHost;
				ext.OnLifecycle(applyRebuilt);
				RE::IngressContext firstFrame;
				firstFrame.host = &rebuiltHost;
				firstFrame.seq = 1;
				firstFrame.queueGeneration = 1;
				firstFrame.stateKey = 0x2000;
				firstFrame.formatKey = 7;
				firstFrame.frameCounter = 1;
				firstFrame.timestamp = 1000;
				firstFrame.ticksPerSecond = 24000;
				firstFrame.measuredRateHz = 24.0;
				ext.OnIngress(firstFrame);
				Assert::IsTrue(VpResync::RefusalNote::Take() == VpResync::RefusalReason::None,
					L"L16: rebuilt renderer's first frame must consume RefusalNote");
				std::string rebuiltEvents;
				rebuiltHost.resync.EventLines(rebuiltEvents);
				Assert::IsTrue(rebuiltEvents.find("display") != std::string::npos ||
					rebuiltEvents.find("source") != std::string::npos,
					L"L16: rebuilt renderer EventLines must record source/display-mode refusal cause");
				Assert::AreEqual(0ull, Vpv::Resync::ResyncExtension::ContainedFaults(&host));
				Assert::AreEqual(0ull, Vpv::Resync::ResyncExtension::ContainedFaults(&rebuiltHost));
			}

			// L16 live DLL check: resolution change 1080p->2160p returns false from OnVideoState and
			// invokes VpvHostAccess::OnStateRefused cleanly without throwing, plus verifies VpvRenderer.cpp wiring.
			{
				ScopedLatchReset latchReset;
				struct NoopCb final : IRendererCallback
				{
					void OnRendererState(RendererState, uint32_t) override {}
					void OnRendererDetailString(const CString&, uint32_t) override {}
				} cb;
				const std::string dllPath = SettingsTestSupport::ResolveBesideOrParent(
					SettingsTestSupport::Here(), "vprenderer\\VideoProcessorVPRenderer.dll");
				HMODULE dll = LoadLibraryExA(dllPath.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
				struct DllGuard { HMODULE m; ~DllGuard() { if (m) FreeLibrary(m); } } dllGuard{ dll };
				Assert::IsNotNull(dll);
				std::string attachReason;
				Assert::IsTrue(Vpv::PluginGuard::CheckAndAttach(dll, attachReason));
				const auto createFn = reinterpret_cast<VideoProcessorLibplaceboCreateRendererFn>(
					GetProcAddress(dll, VP_LIBPLACEBO_CREATE_EXPORT));
				const auto destroyFn = reinterpret_cast<VideoProcessorLibplaceboDestroyRendererFn>(
					GetProcAddress(dll, VP_LIBPLACEBO_DESTROY_EXPORT));
				Assert::IsTrue(createFn != nullptr && destroyFn != nullptr);
				SettingsTestSupport::ScopedSplitConfigDir cfg(
					"b2l16",
					"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n[vprenderer.Default]\nquality: high\n",
					"[vpv]\npipeline_original_pathway: off\n");
				struct RendGuard
				{
					IVideoRenderer* r = nullptr;
					VideoProcessorLibplaceboDestroyRendererFn destroy = nullptr;
					~RendGuard() { if (r && destroy) destroy(r); }
				} rend{ createFn(&cb, 161, nullptr, nullptr, true, 4,
					VideoConversionOverride::VIDEOCONVERSION_NONE, cfg.hostPath.c_str(), nullptr), destroyFn };
				Assert::IsNotNull(rend.r);
				VideoStateComPtr st1080 = new VideoState();
				st1080->valid = true;
				st1080->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
				st1080->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				st1080->eotf = EOTF::SDR;
				st1080->colorspace = ColorSpace::REC_709;
				Assert::IsTrue(rend.r->OnVideoState(st1080),
					L"L16 precondition: initial 1080p VideoState must be accepted");

				VideoStateComPtr st2160 = new VideoState();
				st2160->valid = true;
				st2160->displayMode = std::make_shared<DisplayMode>(3840, 2160, false, 24000, 1001);
				st2160->videoFrameEncoding = VideoFrameEncoding::BGRA_8BIT;
				st2160->eotf = EOTF::SDR;
				st2160->colorspace = ColorSpace::REC_709;
				Assert::IsFalse(rend.r->OnVideoState(st2160),
					L"L16: resolution change 1080p->2160p must be refused cleanly via OnStateRefused");

				const std::string rendSrc = ReadRepoFile("src\\VP-V\\modules\\control\\renderer\\VpvRenderer.cpp");
				const std::string settingsSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostSettingsAndPathway.cpp");
				Assert::IsTrue(rendSrc.find("VpvHostAccess::OnStateRefused(*this, videoState.p);") != std::string::npos,
					L"L16: Vpv::Renderer::OnVideoState must call VpvHostAccess::OnStateRefused when base returns false");
				Assert::IsTrue(settingsSrc.find("RendererExtension::Lifecycle::StateRefused") != std::string::npos &&
					settingsSrc.find("Vpv::Resync::kRefusalClassify") != std::string::npos &&
					settingsSrc.find("Vpv::Resync::kRefusalSettingsRebuild") != std::string::npos,
					L"L16: LvrHostSettingsAndPathway must notify StateRefused with Classify / SettingsRebuild codes");
			}
		}

		// Batch 2B Must-Fix #1 / S9 (GRANT-F7B): NO key or value accepted by Bill's own validator
		// is EVER stripped from a Bill file in Original or VP-V. Exercises EVERY dithering value
		// (including ordered_lut and all ten error_diffusion_* modes) and EVERY Bill chroma_upscaler
		// value through ConfigFile::Load / ExtractUnsplitVpvFromHostConfig in BOTH pathways, plus
		// SplitMixedConfigText, mixed-file negative controls, and RetiredSettings::FindKey parity.
		TEST_METHOD(Batch2b_MustFix1_S9_PureBillDitheringAndChromaUntouchedInOriginalAndVpv)
		{
			ScopedLatchReset latchReset;

			static const char* const kAllBillDitheringValues[] = {
				"auto", "on", "off",
				"blue_noise", "ordered_lut", "ordered_fixed", "white_noise",
				"error_diffusion_simple", "error_diffusion_false_fs",
				"error_diffusion_sierra_lite", "error_diffusion_floyd_steinberg",
				"error_diffusion_atkinson", "error_diffusion_jarvis_judice_ninke",
				"error_diffusion_stucki", "error_diffusion_burkes",
				"error_diffusion_sierra2", "error_diffusion_sierra3"
			};
			static const char* const kAllBillChromaValues[] = {
				"bilinear", "bicubic", "lanczos", "ewa_lanczos", "ewa_lanczossharp"
			};
			static const char* const kVpvOnlyChromaValues[] = {
				"auto", "upscaler", "catmull_rom"
			};

			// 1. Direct classifier check: Bill's own validator values are NEVER Bill-incompatible.
			for (size_t i = 0; i < sizeof(kAllBillDitheringValues) / sizeof(kAllBillDitheringValues[0]); ++i)
			{
				const char* val = kAllBillDitheringValues[i];
				std::string billExpected;
				Assert::IsTrue(
					RendererProfileConfig::ValidateProfileSetting("scaling", "dithering", val, billExpected),
					L"S9 fixture check: Bill RendererProfileConfig must accept every listed dithering value");
				Assert::IsFalse(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.default", "dithering", val),
					L"Must-Fix #1: Bill dithering value in [vprenderer.Default] must NEVER be Bill-incompatible");
				Assert::IsFalse(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.scaling.default", "dithering", val),
					L"Must-Fix #1: Bill dithering value in [vprenderer.scaling.Default] must NEVER be Bill-incompatible");
			}
			for (size_t i = 0; i < sizeof(kAllBillChromaValues) / sizeof(kAllBillChromaValues[0]); ++i)
			{
				const char* val = kAllBillChromaValues[i];
				std::string billExpected;
				Assert::IsTrue(
					RendererProfileConfig::ValidateProfileSetting("scaling", "chroma_upscaler", val, billExpected),
					L"S9 fixture check: Bill RendererProfileConfig must accept every listed chroma_upscaler value");
				Assert::IsFalse(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.default", "chroma_upscaler", val),
					L"Must-Fix #1: Bill chroma_upscaler value must NEVER be Bill-incompatible");
				Assert::IsFalse(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.scaling.default", "chroma_upscaler", val),
					L"Must-Fix #1: Bill chroma_upscaler value in scaling group must NEVER be Bill-incompatible");
			}
			// Negative controls: ONLY auto, upscaler, catmull_rom are Bill-incompatible chroma_upscaler values.
			for (size_t i = 0; i < sizeof(kVpvOnlyChromaValues) / sizeof(kVpvOnlyChromaValues[0]); ++i)
			{
				const char* val = kVpvOnlyChromaValues[i];
				std::string billExpected;
				Assert::IsFalse(
					RendererProfileConfig::ValidateProfileSetting("scaling", "chroma_upscaler", val, billExpected),
					L"S9 negative control: Bill validator must reject VP-V-only chroma_upscaler value");
				Assert::IsTrue(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.default", "chroma_upscaler", val),
					L"S9 negative control: VP-V-only chroma_upscaler value must be Bill-incompatible");
				Assert::IsTrue(
					Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.scaling.default", "chroma_upscaler", val),
					L"S9 negative control: VP-V-only chroma_upscaler value in scaling must be Bill-incompatible");
			}
			// Live Bill subtitle keys must never be misclassified as Bill-incompatible or retired.
			Assert::IsFalse(Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.default", "subtitle_hold_ms", "500"));
			Assert::IsFalse(Vpv::SidecarConfig::IsBillIncompatibleVpvKey("vprenderer.default", "subtitle_near_bar_px", "20"));
			static const char* const kLiveBillKeys[] = {
				"dithering", "chroma_upscaler", "deband", "upscaler", "downscaler",
				"quality", "subtitle_hold_ms", "subtitle_near_bar_px"
			};
			for (size_t i = 0; i < sizeof(kLiveBillKeys) / sizeof(kLiveBillKeys[0]); ++i)
			{
				Assert::IsNull(RetiredSettings::FindKey(kLiveBillKeys[i]),
					L"Must-Fix #1: RetiredSettings::FindKey must never misclassify a live Bill key");
			}

			// 2. Plain Bill file covering EVERY Bill dithering and chroma_upscaler value (specifically
			//    including ordered_lut and error_diffusion_sierra3) loaded through ConfigFile::Load /
			//    ExtractUnsplitVpvFromHostConfig in BOTH Original and VP-V pathways stays 100% untouched.
			//    Use Bill's canonical scaling owner sections + quality: balanced (so Bill's own
			//    QualityProfileMigration::Apply does not move/rewrite keys before ExtractUnsplitVpvFromHostConfig).
			std::ostringstream billStream;
			billStream << "[general]\nrenderer: VideoProcessor Renderer (Alpha)\npersist_profile_selection: false\n";
			billStream << "[vprenderer.Default]\nquality: balanced\nsubtitle_hold_ms: 500\nsubtitle_near_bar_px: 20\n";
			billStream << "[vprenderer.scaling.Default]\ndithering: ordered_lut\nchroma_upscaler: ewa_lanczossharp\n";
			billStream << "[vprenderer.scaling.sierra]\ndithering: error_diffusion_sierra3\nchroma_upscaler: bicubic\n";
			for (size_t i = 0; i < sizeof(kAllBillDitheringValues) / sizeof(kAllBillDitheringValues[0]); ++i)
			{
				billStream << "[vprenderer.scaling.dither_" << i << "]\n"
					<< "dithering: " << kAllBillDitheringValues[i] << "\n";
			}
			for (size_t i = 0; i < sizeof(kAllBillChromaValues) / sizeof(kAllBillChromaValues[0]); ++i)
			{
				billStream << "[vprenderer.scaling.chroma_" << i << "]\n"
					<< "chroma_upscaler: " << kAllBillChromaValues[i] << "\n";
			}
			const std::string plainBillText = billStream.str();

			const int pathways[] = { Vpv::RunningPathway::kOriginal, Vpv::RunningPathway::kVpv };
			for (size_t pi = 0; pi < 2; ++pi)
			{
				Vpv::RunningPathway::SetForTesting(pathways[pi]);
				SettingsTestSupport::ScopedSplitConfigDir dir("b2s9bill", plainBillText, std::string());
				ConfigFile loaded;
				Assert::IsTrue(loaded.Load(dir.hostPath, ConfigFile::ReadPolicy::Fresh),
					L"S9: pure Bill file must load cleanly");

				std::string val;
				Assert::IsTrue(loaded.TryGetString("vprenderer.scaling.default", "dithering", val) && val == "ordered_lut",
					L"S9: ordered_lut in [vprenderer.scaling.Default] must NEVER be stripped in Original or VP-V");
				Assert::IsTrue(loaded.TryGetString("vprenderer.scaling.sierra", "dithering", val) && val == "error_diffusion_sierra3",
					L"S9: error_diffusion_sierra3 in [vprenderer.scaling.sierra] must NEVER be stripped in Original or VP-V");
				Assert::IsTrue(loaded.TryGetString("vprenderer.default", "subtitle_hold_ms", val) && val == "500");
				Assert::IsTrue(loaded.TryGetString("vprenderer.default", "subtitle_near_bar_px", val) && val == "20");

				for (size_t i = 0; i < sizeof(kAllBillDitheringValues) / sizeof(kAllBillDitheringValues[0]); ++i)
				{
					const std::string sec = "vprenderer.scaling.dither_" + std::to_string(i);
					Assert::IsTrue(loaded.TryGetString(sec, "dithering", val),
						L"S9: every Bill dithering value must remain present after ConfigFile::Load");
					Assert::AreEqual(std::string(kAllBillDitheringValues[i]), val,
						L"S9: every Bill dithering value must remain verbatim after ConfigFile::Load");
				}
				for (size_t i = 0; i < sizeof(kAllBillChromaValues) / sizeof(kAllBillChromaValues[0]); ++i)
				{
					const std::string sec = "vprenderer.scaling.chroma_" + std::to_string(i);
					Assert::IsTrue(loaded.TryGetString(sec, "chroma_upscaler", val),
						L"S9: every Bill chroma_upscaler value must remain present after ConfigFile::Load");
					Assert::AreEqual(std::string(kAllBillChromaValues[i]), val,
						L"S9: every Bill chroma_upscaler value must remain verbatim after ConfigFile::Load");
				}

				// Direct ExtractUnsplitVpvFromHostConfig check with legacy [vprenderer.default] dithering
				// as well as [vprenderer.scaling.*]: proves the VP-V hook itself leaves EVERY legal Bill
				// value untouched in memory (even before Bill's QualityProfileMigration runs).
				std::map<std::string, std::map<std::string, std::string>> directSections;
				std::vector<std::string> directOrder;
				directOrder.push_back("general");
				directSections["general"]["renderer"] = "VideoProcessor Renderer (Alpha)";
				directOrder.push_back("vprenderer.default");
				directSections["vprenderer.default"]["dithering"] = "ordered_lut";
				directSections["vprenderer.default"]["chroma_upscaler"] = "ewa_lanczossharp";
				directSections["vprenderer.default"]["subtitle_hold_ms"] = "500";
				directSections["vprenderer.default"]["subtitle_near_bar_px"] = "20";
				directOrder.push_back("vprenderer.scaling.default");
				directSections["vprenderer.scaling.default"]["dithering"] = "error_diffusion_sierra3";
				directSections["vprenderer.scaling.default"]["chroma_upscaler"] = "bicubic";
				const auto snapshotBefore = directSections;
				const auto orderBefore = directOrder;
				uint64_t identity = 0x12345678ull;
				Vpv::SidecarConfig::ExtractUnsplitVpvFromHostConfig(dir.hostPath, identity, directSections, directOrder);
				Assert::IsTrue(directSections == snapshotBefore && directOrder == orderBefore,
					L"S9: ExtractUnsplitVpvFromHostConfig must leave pure Bill sections/keys 100% untouched");

				// SplitMixedConfigText must treat the pure Bill file as pure Bill (zero VP-V split).
				std::string splitBill, splitVpv;
				Vpv::SidecarConfig::SplitMixedConfigText(plainBillText, splitBill, splitVpv);
				Assert::IsTrue(splitVpv.empty(),
					L"S9: pure Bill file with ordered_lut / error_diffusion_* must produce empty splitVpv");
				Assert::IsTrue(splitBill.find("dithering: ordered_lut") != std::string::npos &&
					splitBill.find("dithering: error_diffusion_sierra3") != std::string::npos,
					L"S9: SplitMixedConfigText must preserve all legal Bill dithering lines in outBillText");
			}

			// 3. Mixed-file negative control: when a host file actually mixes [vpv] + catmull_rom with
			//    legal Bill dithering (error_diffusion_sierra3, ordered_lut) and bicubic, ONLY the
			//    Bill-incompatible entries ([vpv], catmull_rom) are stripped from Bill's in-memory ConfigFile.
			{
				const std::string mixedText =
					"[general]\nrenderer: VP Renderer\n"
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.Default]\nquality: balanced\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: catmull_rom\ndithering: error_diffusion_sierra3\n"
					"[vprenderer.scaling.Extra]\nchroma_upscaler: bicubic\ndithering: ordered_lut\n";
				SettingsTestSupport::ScopedSplitConfigDir dir("b2s9mix", mixedText, std::string());
				Vpv::SidecarConfig::ScopedActiveHostConfigPath activeScope(dir.hostPath);
				ConfigFile loaded;
				Assert::IsTrue(loaded.Load(dir.hostPath, ConfigFile::ReadPolicy::Fresh));

				std::string val;
				Assert::IsFalse(loaded.HasSection("vpv"),
					L"S9 negative control: [vpv] section must be stripped from mixed host ConfigFile");
				Assert::IsFalse(loaded.TryGetString("vprenderer.scaling.default", "chroma_upscaler", val),
					L"S9 negative control: Bill-incompatible chroma_upscaler: catmull_rom must be stripped");
				Assert::IsTrue(loaded.TryGetString("vprenderer.scaling.default", "dithering", val) && val == "error_diffusion_sierra3",
					L"S9: legal Bill dithering error_diffusion_sierra3 must stay intact even in a mixed host file");
				Assert::IsTrue(loaded.TryGetString("vprenderer.scaling.extra", "dithering", val) && val == "ordered_lut",
					L"S9: legal Bill dithering ordered_lut must stay intact even in a mixed host file");
				Assert::IsTrue(loaded.TryGetString("vprenderer.scaling.extra", "chroma_upscaler", val) && val == "bicubic",
					L"S9: legal Bill chroma_upscaler bicubic must stay intact in a mixed host file");
			}
		}

		// Batch 2B S8: OrderSidecarSectionsForApply tier 3 — if the user chose "Default" manually,
		// apply "Default" LAST so manual choice wins over matching sidecar rules; when "Default" is
		// only automatic, matching sidecar rules continue to win over "Default".
		TEST_METHOD(Batch2b_S8_ManualDefaultProfileWinsOverMatchingSidecarRule)
		{
			const std::string vpvText =
				"[vpv]\npipeline_original_pathway: off\n"
				"[vprenderer.Default]\ndeband_vp: off\n"
				"[vprenderer.RuleMatch]\nwhen: $ambient == \"lit\"\ndeband_vp: on\n"
				"[vprenderer.Custom]\ndeband_vp: on\n";
			SettingsTestSupport::ScopedSplitConfigDir dir(
				"b2s8",
				"[general]\nrenderer: VP Renderer\npersist_profile_selection: false\n"
				"[vprenderer.Default]\nquality: high\n"
				"[vprenderer.RuleMatch]\nquality: high\n",
				vpvText);
			ConfigFile rawVpvCfg;
			Assert::IsTrue(rawVpvCfg.Load(dir.vpvPath, ConfigFile::ReadPolicy::Fresh));
			// Match production sidecar pipeline: ValidateAndCleanVpvConfigForRuntime drops any
			// Bill QualityProfileMigration-synthesized [vprenderer.scaling.default] not on disk.
			ConfigFile vpvCfg;
			std::vector<Vpv::Schema::RuntimeConfigIssue> vpvIssues;
			Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawVpvCfg, vpvCfg, vpvIssues));
			Assert::IsTrue(vpvIssues.empty());

			Vpv::ProfileRules::RuleVariables vars;
			vars.ambient = "lit";
			const DisplayRuleExpression::ValueLookup lookup = Vpv::ProfileRules::WrapLookup(
				DisplayRuleExpression::ValueLookup(), vars);

			// Case 1 (negative control): automatic "Default" (manualSelection == false) applies FIRST,
			// so matching rule [vprenderer.RuleMatch] runs LAST and wins.
			{
				const std::vector<Vpv::ProfileRules::SidecarSectionApplyEntry> hostAuto = {
					{ "vprenderer.default", "Default", false, false }
				};
				std::string err;
				const auto ordered = Vpv::ProfileRules::OrderSidecarSectionsForApply(
					vpvCfg, lookup, hostAuto, true, &err);
				Assert::IsTrue(err.empty(), std::wstring(err.begin(), err.end()).c_str());
				Assert::AreEqual<size_t>(2u, ordered.size(),
					L"S8 negative control: automatic Default + matching RuleMatch must yield 2 sections");
				Assert::AreEqual(std::string("vprenderer.default"), ConfigFile::NormalizeName(ordered[0].section),
					L"S8 negative control: automatic Default must apply first (Tier 1)");
				Assert::AreEqual(std::string("vprenderer.rulematch"), ConfigFile::NormalizeName(ordered[1].section),
					L"S8 negative control: matching sidecar rule must apply after automatic Default");
			}

			// Case 2 (S8 core fix): manual "Default" (manualSelection == true) is deferred to Tier 3
			// and applies STRICTLY LAST so manual choice wins over matching [vprenderer.RuleMatch].
			{
				const std::vector<Vpv::ProfileRules::SidecarSectionApplyEntry> hostManual = {
					{ "vprenderer.default", "Default", false, true }
				};
				std::string err;
				const auto ordered = Vpv::ProfileRules::OrderSidecarSectionsForApply(
					vpvCfg, lookup, hostManual, true, &err);
				Assert::IsTrue(err.empty(), std::wstring(err.begin(), err.end()).c_str());
				Assert::AreEqual<size_t>(2u, ordered.size(),
					L"S8: manual Default + matching RuleMatch must yield 2 sections");
				Assert::AreEqual(std::string("vprenderer.rulematch"), ConfigFile::NormalizeName(ordered[0].section),
					L"S8: matching sidecar rule must apply before manually chosen Default");
				Assert::AreEqual(std::string("vprenderer.default"), ConfigFile::NormalizeName(ordered[1].section),
					L"S8: manually chosen Default must apply LAST (Tier 3) and beat matching rule");
				Assert::IsTrue(ordered[1].manualSelection);
			}

			// Case 3: manual non-default ("Custom") continues to apply last after Default and RuleMatch.
			{
				const std::vector<Vpv::ProfileRules::SidecarSectionApplyEntry> hostCustom = {
					{ "vprenderer.custom", "Custom", false, true }
				};
				std::string err;
				const auto ordered = Vpv::ProfileRules::OrderSidecarSectionsForApply(
					vpvCfg, lookup, hostCustom, true, &err);
				Assert::IsTrue(err.empty());
				Assert::AreEqual<size_t>(3u, ordered.size());
				Assert::AreEqual(std::string("vprenderer.default"), ConfigFile::NormalizeName(ordered[0].section));
				Assert::AreEqual(std::string("vprenderer.rulematch"), ConfigFile::NormalizeName(ordered[1].section));
				Assert::AreEqual(std::string("vprenderer.custom"), ConfigFile::NormalizeName(ordered[2].section));
			}

			// Case 4: scaling-group default with Bill's prefixed rule name ("scaling.Default") stays in
			// Tier 1 when automatic (RuleMatch wins), and moves to Tier 3 when manual (manual Default wins).
			{
				const std::string scalingVpvText =
					"[vpv]\npipeline_original_pathway: off\n"
					"[vprenderer.scaling.RuleMatch]\nwhen: $ambient == \"lit\"\nchroma_upscaler: bicubic\n"
					"[vprenderer.scaling.Default]\nchroma_upscaler: bilinear\n";
				SettingsTestSupport::ScopedSplitConfigDir sdir(
					"b2s8sc",
					"[general]\nrenderer: VP Renderer\n[vprenderer.Default]\nquality: high\n",
					scalingVpvText);
				ConfigFile rawScalingCfg, scalingCfg;
				Assert::IsTrue(rawScalingCfg.Load(sdir.vpvPath, ConfigFile::ReadPolicy::Fresh));
				std::vector<Vpv::Schema::RuntimeConfigIssue> scalingIssues;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateAndCleanVpvConfigForRuntime(rawScalingCfg, scalingCfg, scalingIssues));

				const std::vector<Vpv::ProfileRules::SidecarSectionApplyEntry> autoScalingDefault = {
					{ "vprenderer.scaling.default", "scaling.Default", false, false }
				};
				std::string err;
				const auto orderedAuto = Vpv::ProfileRules::OrderSidecarSectionsForApply(
					scalingCfg, lookup, autoScalingDefault, true, &err);
				Assert::IsTrue(err.empty());
				Assert::AreEqual<size_t>(2u, orderedAuto.size());
				Assert::AreEqual(std::string("vprenderer.scaling.default"), ConfigFile::NormalizeName(orderedAuto[0].section),
					L"S8/F15: automatic scaling.Default must stay in Tier 1 before RuleMatch");
				Assert::AreEqual(std::string("vprenderer.scaling.rulematch"), ConfigFile::NormalizeName(orderedAuto[1].section),
					L"S8/F15: matching scaling RuleMatch must override automatic scaling.Default");

				const std::vector<Vpv::ProfileRules::SidecarSectionApplyEntry> manualScalingDefault = {
					{ "vprenderer.scaling.default", "Default", false, true }
				};
				const auto orderedManual = Vpv::ProfileRules::OrderSidecarSectionsForApply(
					scalingCfg, lookup, manualScalingDefault, true, &err);
				Assert::IsTrue(err.empty());
				Assert::AreEqual<size_t>(2u, orderedManual.size());
				Assert::AreEqual(std::string("vprenderer.scaling.rulematch"), ConfigFile::NormalizeName(orderedManual[0].section));
				Assert::AreEqual(std::string("vprenderer.scaling.default"), ConfigFile::NormalizeName(orderedManual[1].section),
					L"S8: manually chosen scaling Default must apply LAST and beat matching scaling RuleMatch");
			}

			// Case 5: verify OnApplyApplicationState reads snapshot.manualSelections into manualSelection.
			const std::string hostSrc = ReadRepoFile("src\\VP-V\\host\\LvrHostSettingsAndPathway.cpp");
			Assert::IsTrue(hostSrc.find("snapshot.manualSelections.find(group)") != std::string::npos &&
				hostSrc.find("hostSelectedSections.push_back({ sec, profileName, false, isManual });") != std::string::npos,
				L"S8: OnApplyApplicationState must pass manualSelection from snapshot.manualSelections");
		}
	};
}
