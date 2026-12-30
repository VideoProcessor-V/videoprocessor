// VP Renderer filter (2026-10-17): FileHost - where VideoProcessor.cfg is
// looked for (registry InstallDir, the filter's folder, %LOCALAPPDATA%, with
// the registry and paths injected), the change debounce, the filter's own
// [general] settings, and the profile runtime it owns: rules see source=file,
// snapshots reach the renderer through ApplyApplicationState, and an edited
// file is re-applied once.
#include "pch.h"
#include "CppUnitTest.h"
#include <ConfigFile.h>
#include <MainConfigSchema.h>
#include <VP-V/modules/control/config/VpvProfilePolicy.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/input/capture/filesource/FileHost.h>
#include <VP-V/tests/support/UniqueTempPath.h>
#include <Windows.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <string>
#include <system_error>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Tests
{
	namespace
	{
		std::wstring FileHostWide(const std::string& text) { return std::wstring(text.begin(), text.end()); }

		FileSource::FileHostEnvironment FakeEnvironment(const std::wstring* installDir, const std::wstring& module,
			const std::wstring& localAppData, const std::set<std::wstring>& existing)
		{
			FileSource::FileHostEnvironment environment;
			const bool hasInstall = installDir != nullptr;
			const std::wstring install = hasInstall ? *installDir : std::wstring();
			environment.installDir = [hasInstall, install](std::wstring& directory)
			{
				directory = install;
				return hasInstall;
			};
			environment.moduleDirectory = [module]() { return module; };
			environment.localAppData = [localAppData]() { return localAppData; };
			environment.fileExists = [existing](const std::wstring& path) { return existing.count(path) != 0; };
			return environment;
		}

		struct FileHostTempDirectory
		{
			VpvTestSupport::ScopedTempDir tempDir;
			std::string path;
			FileHostTempDirectory()
				: tempDir("vpfilehost"), path(tempDir.path)
			{
			}
			std::string ConfigPath() const { return path + "\\VideoProcessor.cfg"; }
			std::string VpvPath() const { return path + "\\vpv.cfg"; }
			void Write(const std::string& text) const
			{
				std::ofstream out(ConfigPath(), std::ios::trunc | std::ios::binary);
				out << text;
			}
			void WriteVpv(const std::string& text) const
			{
				std::ofstream out(VpvPath(), std::ios::trunc | std::ios::binary);
				out << text;
			}
		};

		struct ActiveRuleVarsGuard
		{
			Vpv::ProfileRules::RuleVariables prev;
			ActiveRuleVarsGuard() : prev(Vpv::ProfileRules::ActiveRuleVariables()) {}
			~ActiveRuleVarsGuard() { Vpv::ProfileRules::SetActiveRuleVariables(prev); }
			ActiveRuleVarsGuard(const ActiveRuleVarsGuard&) = delete;
			ActiveRuleVarsGuard& operator=(const ActiveRuleVarsGuard&) = delete;
		};

		struct HostGuard
		{
			FileSource::FileHost& host;
			explicit HostGuard(FileSource::FileHost& h) : host(h) {}
			~HostGuard()
			{
				host.Stop();
				host.SetRenderer(nullptr);
				host.SetApplyHandler({});
			}
			HostGuard(const HostGuard&) = delete;
			HostGuard& operator=(const HostGuard&) = delete;
		};

		class FileHostFakeRenderer : public IVideoRenderer
		{
		public:
			size_t GetConvertedQueueSize() override { return 0; }
			bool OnVideoState(VideoStateComPtr&) override { return true; }
			void OnVideoFrame(VideoFrame&) override {}
			HRESULT OnWindowsEvent(LONG_PTR, LONG_PTR) override { return S_OK; }
			void Build() override {}
			void Start() override {}
			void Stop() override {}
			void Reset() override {}
			void OnSize() override {}
			void OnPaint() override {}
			void SetFrameQueueMaxSize(size_t) override {}
			void SetSceneAwareTimingCorrection(bool) override {}
			size_t GetFrameQueueSize() override { return 0; }
			double EntryLatencyMs() const override { return 0; }
			double ExitLatencyMs() const override { return 0; }
			uint64_t DroppedFrameCount() const override { return 0; }

			bool ApplyApplicationState(const UnifiedProfileRuntime::Snapshot& snapshot, CString& activeState,
				bool& rendererRestartRequired, bool& liveResetRequired) override
			{
				activeState = CString(TEXT("fake"));
				rendererRestartRequired = false;
				liveResetRequired = false;
				++applies;
				lastGeneration = snapshot.generation;
				std::string value;
				lastSource = snapshot.LookupVariable("source", value) ? value : std::string();
				const auto display = snapshot.effectiveSelections.find("display");
				lastDisplay = display != snapshot.effectiveSelections.end() && !display->second.empty() ?
					display->second.front() : std::string();
				std::string offset;
				if (snapshot.configuration)
				{
					ConfigFile effectiveVpv;
					if (Vpv::SidecarConfig::LoadEffective(*snapshot.configuration, effectiveVpv))
						effectiveVpv.TryGetString("general", "file_av_offset_ms", offset);
				}
				lastOffset = offset;
				return true;
			}

			int applies = 0;
			uint64_t lastGeneration = 0;
			std::string lastSource;
			std::string lastDisplay;
			std::string lastOffset;
		};

		const char* const kFileHostBillConfig =
			"[general]\npersist_profile_selection: false\n"
			"[vprenderer.everyday]\nquality: high\n"
			"[vprenderer.hdr_files]\nwhen: $eotf==\"pq\"\nsdr_black_nits: 0.05\n";

		const char* const kFileHostVpvConfig =
			"[general]\nfile_av_offset_ms: -120\nfile_led_holdover_ms: 1500\n"
			"[vprenderer.everyday]\nsaturation: 0\n"
			"[vprenderer.files]\nwhen: $source==\"file\"\nsaturation: 5\n"
			"[vprenderer.live]\nwhen: $source==\"capture\"\nsaturation: -5\n";
	}

	TEST_CLASS(FileHostTests)
	{
	public:
		TEST_METHOD(CandidatesFollowRegistryModuleThenLocalAppData)
		{
			const std::wstring install = L"C:\\Program Files\\VideoProcessor";
			const auto environment = FakeEnvironment(&install, L"D:\\filters\\", L"C:\\Users\\me\\AppData\\Local", {});
			const std::vector<std::wstring> candidates = FileSource::ConfigurationCandidates(environment);
			Assert::AreEqual(static_cast<size_t>(3), candidates.size());
			Assert::AreEqual(std::wstring(L"C:\\Program Files\\VideoProcessor\\VideoProcessor.cfg"), candidates[0]);
			Assert::AreEqual(std::wstring(L"D:\\filters\\VideoProcessor.cfg"), candidates[1]);
			Assert::AreEqual(std::wstring(L"C:\\Users\\me\\AppData\\Local\\VideoProcessor\\VideoProcessor.cfg"),
				candidates[2]);
		}

		TEST_METHOD(LocateTakesTheFirstThatExists)
		{
			const std::wstring install = L"C:\\VP";
			const std::wstring installCfg = L"C:\\VP\\VideoProcessor.cfg";
			const std::wstring moduleCfg = L"D:\\ax\\VideoProcessor.cfg";
			const std::wstring localCfg = L"E:\\local\\VideoProcessor\\VideoProcessor.cfg";
			std::wstring path;
			Assert::IsTrue(FileSource::LocateConfiguration(
				FakeEnvironment(&install, L"D:\\ax", L"E:\\local", { installCfg, moduleCfg, localCfg }), path));
			Assert::AreEqual(installCfg, path, L"the registry's install folder first");
			Assert::IsTrue(FileSource::LocateConfiguration(
				FakeEnvironment(&install, L"D:\\ax", L"E:\\local", { moduleCfg, localCfg }), path));
			Assert::AreEqual(moduleCfg, path, L"then the filter's own folder");
			Assert::IsTrue(FileSource::LocateConfiguration(
				FakeEnvironment(&install, L"D:\\ax", L"E:\\local", { localCfg }), path));
			Assert::AreEqual(localCfg, path, L"then %LOCALAPPDATA%\\VideoProcessor");
			Assert::IsTrue(FileSource::LocateConfiguration(
				FakeEnvironment(nullptr, L"D:\\ax", L"E:\\local", { installCfg, moduleCfg }), path));
			Assert::AreEqual(moduleCfg, path, L"no registry value: the install folder is not guessed");
			Assert::IsFalse(FileSource::LocateConfiguration(
				FakeEnvironment(&install, L"D:\\ax", L"E:\\local", {}), path));
			Assert::IsTrue(path.empty());
		}

		TEST_METHOD(SameFolderIsListedOnceAndEmptySourcesAreSkipped)
		{
			const std::wstring install = L"D:\\ax\\";
			const auto candidates = FileSource::ConfigurationCandidates(FakeEnvironment(&install, L"d:\\AX", L"", {}));
			Assert::AreEqual(static_cast<size_t>(1), candidates.size(), L"the install folder is the module folder");
			Assert::AreEqual(std::wstring(L"D:\\ax\\VideoProcessor.cfg"), candidates[0]);
		}

		TEST_METHOD(DebounceCoalescesABurst)
		{
			FileSource::ChangeDebouncer debouncer(300, 2000);
			Assert::AreEqual(FileSource::ChangeDebouncer::NoWait(), debouncer.WaitMs(0), L"idle");
			Assert::IsFalse(debouncer.Due(0));
			debouncer.OnChange(1000);
			debouncer.OnChange(1100);
			debouncer.OnChange(1200);
			Assert::IsFalse(debouncer.Due(1400), L"still inside the quiet period");
			Assert::AreEqual(100u, debouncer.WaitMs(1400));
			Assert::IsTrue(debouncer.Due(1500), L"quiet for 300 ms: due");
			Assert::IsFalse(debouncer.Due(1600), L"once per burst");
			Assert::IsFalse(debouncer.Pending());
		}

		TEST_METHOD(DebounceHasAMaximumDelay)
		{
			FileSource::ChangeDebouncer debouncer(300, 2000);
			uint64_t now = 0;
			bool due = false;
			for (; now <= 3000 && !due; now += 100)
			{
				debouncer.OnChange(now);
				due = debouncer.Due(now);
			}
			Assert::IsTrue(due, L"a file that keeps changing is still reloaded");
			Assert::AreEqual(static_cast<uint64_t>(2100), now, L"at the maximum delay after the first change");
		}

		TEST_METHOD(SettingsReadValidateAndDefault)
		{
			FileHostTempDirectory directory;
			directory.Write("[general]\nfile_av_offset_ms: -250\nfile_led_holdover_ms: 0\n");
			ConfigFile config;
			Assert::IsTrue(config.Load(directory.ConfigPath(), ConfigFile::ReadPolicy::Fresh));
			FileSource::FileHostSettings settings = FileSource::ReadFileHostSettings(config);
			Assert::AreEqual(-250, settings.avOffsetMs);
			Assert::AreEqual(0u, settings.ledHoldoverMs);

			directory.Write("[general]\nrenderer: VP Renderer\n");
			Assert::IsTrue(config.Load(directory.ConfigPath(), ConfigFile::ReadPolicy::Fresh));
			settings = FileSource::ReadFileHostSettings(config);
			Assert::AreEqual(0, settings.avOffsetMs, L"default offset");
			Assert::AreEqual(3000u, settings.ledHoldoverMs, L"default hold-over");

			directory.WriteVpv("[general]\nfile_av_offset_ms: 2001\nfile_led_holdover_ms: soon\n");
			Assert::IsTrue(config.Load(directory.VpvPath(), ConfigFile::ReadPolicy::Fresh));
			std::vector<std::string> problems;
			settings = FileSource::ReadFileHostSettings(config, &problems);
			Assert::AreEqual(0, settings.avOffsetMs, L"out of range keeps the default");
			Assert::AreEqual(3000u, settings.ledHoldoverMs);
			Assert::AreEqual(static_cast<size_t>(2), problems.size());
			std::string error;
			Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(config, error), L"the VP-V sidecar schema refuses them");

			directory.WriteVpv("[general]\nfile_av_offset_ms: -2000\nfile_led_holdover_ms: 30000\n");
			Assert::IsTrue(config.Load(directory.VpvPath(), ConfigFile::ReadPolicy::Fresh));
			Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(config, error), FileHostWide(error).c_str());

			// Bill-purity negative control: Bill's untouched MainConfigSchema rejects file_av_offset_ms in VideoProcessor.cfg.
			directory.Write("[general]\nfile_av_offset_ms: -2000\nfile_led_holdover_ms: 30000\n[vprenderer.a]\nquality: high\n");
			ConfigFile billRejected;
			Assert::IsTrue(billRejected.Load(directory.ConfigPath(), ConfigFile::ReadPolicy::Fresh));
			Assert::IsFalse(MainConfigSchema::Validate(billRejected, error),
				L"Bill purity negative control: Bill's startup schema must reject VP-V file_av_offset_ms");
		}

		TEST_METHOD(HostResolvesFileRulesAndAppliesToTheRenderer)
		{
			ActiveRuleVarsGuard ruleVarsGuard;
			FileHostTempDirectory directory;
			directory.Write(kFileHostBillConfig);
			directory.WriteVpv(kFileHostVpvConfig);
			const std::wstring module = FileHostWide(directory.path);
			FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
			environment.installDir = [](std::wstring&) { return false; };
			environment.moduleDirectory = [module]() { return module; };
			environment.localAppData = []() { return std::wstring(); };
			FileHostFakeRenderer renderer;
			int handled = 0;
			FileSource::FileHost host(environment);
			HostGuard hostGuard(host);
			std::string error;
			Assert::IsTrue(host.Start(error, false), FileHostWide(error).c_str());
			Assert::AreEqual(FileHostWide(directory.ConfigPath()), host.ConfigurationPath());
			Assert::AreEqual(-120, host.AvOffsetMs());
			Assert::AreEqual(1500u, host.LedHoldoverMs());
			std::string source;
			Assert::IsTrue(host.RuleLookup()("source", source));
			Assert::AreEqual(std::string("file"), source, L"the filter's rules see source=file");
			{
				ConfigFile vpvCfg;
				Assert::IsTrue(vpvCfg.Load(directory.VpvPath(), ConfigFile::ReadPolicy::Fresh));
				Vpv::ProfileRules::Model vpvModel;
				Assert::IsTrue(Vpv::ProfileRules::ReadDisplayProfiles(vpvCfg, vpvModel, error), FileHostWide(error).c_str());
				std::string vpvSelected;
				Assert::IsTrue(Vpv::ProfileRules::SelectDisplayProfile(vpvModel, host.RuleLookup(), vpvSelected, error),
					FileHostWide(error).c_str());
				Assert::AreEqual(std::string("files"), vpvSelected, L"the VP-V sidecar source==file profile is selected");
			}

			host.SetApplyHandler([&handled](const FileSource::FileHost::ApplyOutcome& outcome)
			{
				if (outcome.applied) ++handled;
			});
			host.SetRenderer(&renderer);
			Assert::AreEqual(1, renderer.applies, L"attaching the renderer applies the current snapshot");
			Assert::AreEqual(1, handled);
			Assert::AreEqual(std::string("everyday"), renderer.lastDisplay, L"Bill's pure display profile is active");
			Assert::AreEqual(std::string("-120"), renderer.lastOffset, L"sibling vpv.cfg offset is visible");

			Assert::IsFalse(host.ReloadIfChanged(error), L"unchanged content is not re-applied");
			Assert::AreEqual(1, renderer.applies);

			std::string editedVpv(kFileHostVpvConfig);
			editedVpv.replace(editedVpv.find("file_av_offset_ms: -120"), 23, "file_av_offset_ms: 40");
			directory.WriteVpv(editedVpv);
			Assert::IsTrue(host.ReloadIfChanged(error), FileHostWide(error).c_str());
			Assert::AreEqual(40, host.AvOffsetMs(), L"the edited offset is taken from vpv.cfg");
			Assert::AreEqual(2, renderer.applies, L"the edit is applied once");
			Assert::AreEqual(std::string("40"), renderer.lastOffset, L"the renderer gets the new configuration");
			Assert::IsFalse(host.ReloadIfChanged(error));
			Assert::AreEqual(2, renderer.applies);

			// A rejected edit keeps the last profiles and does not reach the renderer.
			directory.Write(std::string(kFileHostBillConfig) + "[vprenderer.broken]\nwhen: $nonsense==\"x\"\n");
			Assert::IsFalse(host.ReloadIfChanged(error));
			Assert::IsFalse(error.empty());
			Assert::AreEqual(2, renderer.applies);

			host.SetRenderer(nullptr);
			directory.Write(kFileHostBillConfig);
			directory.WriteVpv(kFileHostVpvConfig);
			Assert::IsTrue(host.ReloadIfChanged(error), FileHostWide(error).c_str());
			Assert::AreEqual(2, renderer.applies, L"no renderer attached: nothing applied");
			host.Stop();
		}

		TEST_METHOD(MissingConfigurationKeepsDefaults)
		{
			ActiveRuleVarsGuard ruleVarsGuard;
			FileHostFakeRenderer renderer;
			FileSource::FileHost host(FakeEnvironment(nullptr, L"Z:\\nowhere", L"", {}));
			HostGuard hostGuard(host);
			std::string error;
			Assert::IsFalse(host.Start(error, false));
			Assert::IsTrue(error.find("not found") != std::string::npos, FileHostWide(error).c_str());
			Assert::AreEqual(0, host.AvOffsetMs());
			Assert::AreEqual(3000u, host.LedHoldoverMs());
			Assert::IsTrue(host.Snapshot() == nullptr);
			host.SetRenderer(&renderer);
			Assert::AreEqual(0, renderer.applies, L"no snapshot: nothing applied");
			host.SetRenderer(nullptr);
		}

		TEST_METHOD(WatcherReappliesAnEditedFile)
		{
			ActiveRuleVarsGuard ruleVarsGuard;
			FileHostTempDirectory directory;
			directory.Write(kFileHostBillConfig);
			directory.WriteVpv(kFileHostVpvConfig);
			const std::wstring module = FileHostWide(directory.path);
			FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
			environment.installDir = [](std::wstring&) { return false; };
			environment.moduleDirectory = [module]() { return module; };
			FileSource::FileHost host(environment);
			HostGuard hostGuard(host);
			std::string error;
			Assert::IsTrue(host.Start(error, true), FileHostWide(error).c_str());
			std::string editedVpv(kFileHostVpvConfig);
			editedVpv.replace(editedVpv.find("file_av_offset_ms: -120"), 23, "file_av_offset_ms: 75");
			directory.WriteVpv(editedVpv);
			const ULONGLONG deadline = GetTickCount64() + 10000;
			while (host.AvOffsetMs() != 75 && GetTickCount64() < deadline)
				Sleep(20);
			Assert::AreEqual(75, host.AvOffsetMs(), L"the watcher picked up the vpv.cfg edit after the debounce");
			host.Stop();
		}

		TEST_METHOD(CorruptSiblingVpvCfgFailsClosedAtStartAndPreservesLastValidOnReload)
		{
			ActiveRuleVarsGuard ruleVarsGuard;

			auto writeText = [](const std::string& path, const std::string& text)
			{
				std::ofstream out(path, std::ios::trunc | std::ios::binary);
				out << text;
			};

			// Part A: M1/F6 (AUDIT-3-8-A §5 granted): malformed sibling vpv.cfg at cold Start() stays on VP-V
			// with VP-V defaults (OriginalPathway == false, LedHoldoverMs == FileLedHoldoverDefaultMs),
			// emits a non-empty diagnostic log message, and still loads/applies Bill's valid VideoProcessor.cfg.
			{
				struct ScopedLogCapture
				{
					static std::string& Buf() { static std::string s; return s; }
					static void Sink(const char* line) { if (line) { Buf() += line; Buf().push_back('\n'); } }
					ScopedLogCapture() { Buf().clear(); DebugLog::SetExternalSink(&Sink); }
					~ScopedLogCapture() { DebugLog::SetExternalSink(nullptr); }
				} logCap;
				VpvTestSupport::ScopedTempDir dir("vpfilehost-corrupt-start");
				writeText(dir.path + "\\VideoProcessor.cfg", kFileHostBillConfig);
				writeText(dir.path + "\\vpv.cfg", "[general\nfile_av_offset_ms: -120\nfile_led_holdover_ms: 1500\n");
				const std::wstring module = FileHostWide(dir.path);
				FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
				environment.installDir = [](std::wstring&) { return false; };
				environment.moduleDirectory = [module]() { return module; };
				environment.localAppData = []() { return std::wstring(); };

				FileHostFakeRenderer renderer;
				FileSource::FileHost host(environment);
				HostGuard hostGuard(host);
				std::string error;
				Assert::IsTrue(host.Start(error, false), FileHostWide(error).c_str());
				Assert::IsTrue(error.empty(), L"L7: error must remain empty when Start() returns true");
				Assert::IsFalse(host.LastSidecarWarning().empty(),
					L"L7: LastSidecarWarning() must expose rejected sibling vpv.cfg warning on Start() == true");
				Assert::IsTrue(host.LastSidecarWarning().find("vpv.cfg") != std::string::npos,
					L"L7: LastSidecarWarning() must name vpv.cfg");
				Assert::IsFalse(host.OriginalPathway(), L"corrupt sibling vpv.cfg at Start stays on VP-V pathway");
				Assert::AreEqual(MainConfigSchema::FileAvOffsetDefaultMs, host.AvOffsetMs(), L"corrupt sibling vpv.cfg keeps VP-V default AvOffsetMs");
				Assert::AreEqual(static_cast<uint32_t>(MainConfigSchema::FileLedHoldoverDefaultMs), host.LedHoldoverMs(), L"corrupt sibling vpv.cfg keeps VP-V default LedHoldoverMs");
				Assert::IsFalse(ScopedLogCapture::Buf().empty(), L"corrupt sibling vpv.cfg must emit a non-empty diagnostic message");
				host.SetRenderer(&renderer);
				Assert::AreEqual(1, renderer.applies, L"Bill's VideoProcessor.cfg must still apply when vpv.cfg is rejected");
				Assert::AreEqual(std::string("everyday"), renderer.lastDisplay);

				// Fixing vpv.cfg and reloading clears LastSidecarWarning().
				writeText(dir.path + "\\vpv.cfg",
					"[general]\nfile_av_offset_ms: -40\nfile_led_holdover_ms: 800\n");
				std::string reloadErr;
				Assert::IsTrue(host.ReloadIfChanged(reloadErr), FileHostWide(reloadErr).c_str());
				Assert::IsTrue(host.LastSidecarWarning().empty(),
					L"L7: valid vpv.cfg reload must clear LastSidecarWarning()");
			}

			// F2-04 pre-fix RED regression test: Start() failing on a corrupt/missing primary config
			// MUST clear any stale LastSidecarWarning() carried over from a previous session.
			{
				VpvTestSupport::ScopedTempDir dir("vpfilehost-f204-stale-warn");
				writeText(dir.path + "\\VideoProcessor.cfg", kFileHostBillConfig);
				writeText(dir.path + "\\vpv.cfg", "[general\nfile_av_offset_ms: -40\n");
				const std::wstring module = FileHostWide(dir.path);
				FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
				environment.installDir = [](std::wstring&) { return false; };
				environment.moduleDirectory = [module]() { return module; };
				environment.localAppData = []() { return std::wstring(); };

				FileSource::FileHost host(environment);
				HostGuard hostGuard(host);
				std::string error;
				Assert::IsTrue(host.Start(error, false), FileHostWide(error).c_str());
				Assert::IsFalse(host.LastSidecarWarning().empty(),
					L"F2-04 precondition: initial Start() with corrupt vpv.cfg must populate LastSidecarWarning()");

				std::string failErr;
				host.Stop();
				// Re-start with a removed primary config on the same host instance so Start() fails.
				Assert::AreEqual(0, std::remove((dir.path + "\\VideoProcessor.cfg").c_str()),
					L"F2-04 precondition: remove VideoProcessor.cfg must succeed");
				Assert::IsFalse(host.Start(failErr, false),
					L"F2-04 precondition: Start() with removed VideoProcessor.cfg must return false");
				Assert::IsTrue(host.LastSidecarWarning().empty(),
					L"F2-04: failed Start() must clear stale LastSidecarWarning() from the previous session");
			}

			// Part B: corrupt vpv.cfg edit during ReloadIfChanged() is rejected and preserves last valid state.
			{
				VpvTestSupport::ScopedTempDir dir("vpfilehost-corrupt-reload");
				writeText(dir.path + "\\VideoProcessor.cfg", kFileHostBillConfig);
				writeText(dir.path + "\\vpv.cfg",
					"[general]\nfile_av_offset_ms: -120\nfile_led_holdover_ms: 500\n"
					"[vprenderer.everyday]\nsaturation: 0\n");
				const std::wstring module = FileHostWide(dir.path);
				FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
				environment.installDir = [](std::wstring&) { return false; };
				environment.moduleDirectory = [module]() { return module; };
				environment.localAppData = []() { return std::wstring(); };

				FileHostFakeRenderer renderer;
				FileSource::FileHost host(environment);
				HostGuard hostGuard(host);
				std::string error;
				Assert::IsTrue(host.Start(error, false), FileHostWide(error).c_str());
				Assert::IsTrue(host.LastSidecarWarning().empty(),
					L"L7 negative control: clean Start() with valid vpv.cfg must leave LastSidecarWarning() empty");
				host.SetRenderer(&renderer);
				Assert::AreEqual(-120, host.AvOffsetMs());
				Assert::AreEqual(500u, host.LedHoldoverMs());
				Assert::IsFalse(host.OriginalPathway());
				Assert::AreEqual(1, renderer.applies);

				writeText(dir.path + "\\vpv.cfg", "[general\nfile_av_offset_ms: 999\nfile_led_holdover_ms: 9000\n");
				error.clear();
				Assert::IsFalse(host.ReloadIfChanged(error), L"corrupt mid-edit vpv.cfg must be rejected on reload");
				Assert::IsFalse(error.empty());
				Assert::AreEqual(-120, host.AvOffsetMs(), L"last valid AvOffsetMs must be preserved");
				Assert::AreEqual(500u, host.LedHoldoverMs(), L"last valid LedHoldoverMs must be preserved");
				Assert::IsFalse(host.OriginalPathway(), L"last valid VP-V pathway state must be preserved");
				Assert::AreEqual(1, renderer.applies, L"rejected reload must not re-apply to renderer");
			}
		}

		TEST_METHOD(VideoStateRendererNameAndRefreshRateChangesReevaluateProfiles)
		{
			ActiveRuleVarsGuard ruleVarsGuard;

			VpvTestSupport::ScopedTempDir dir("vpfilehost-live-rules");
			{
				std::ofstream out(dir.path + "\\VideoProcessor.cfg", std::ios::trunc | std::ios::binary);
				out << "[general]\npersist_profile_selection: false\n"
					"[vprenderer.everyday]\nquality: high\n"
					"[vprenderer.sdr]\nwhen: $eotf == \"sdr\"\nsdr_black_nits: 0.01\n"
					"[vprenderer.hdr_fast]\nwhen: $eotf == \"pq\" && $actual_refresh > 100 && $renderer == \"libplacebo\"\nsdr_black_nits: 0.02\n"
					"[vprenderer.hdr]\nwhen: $eotf == \"pq\"\nsdr_black_nits: 0.05\n";
			}

			const std::wstring module = FileHostWide(dir.path);
			FileSource::FileHostEnvironment environment = FileSource::FileHostEnvironment::System();
			environment.installDir = [](std::wstring&) { return false; };
			environment.moduleDirectory = [module]() { return module; };
			environment.localAppData = []() { return std::wstring(); };

			FileHostFakeRenderer renderer;
			FileSource::FileHost host(environment);
			HostGuard hostGuard(host);
			std::string error;
			Assert::IsTrue(host.Start(error, false), FileHostWide(error).c_str());
			host.SetRenderer(&renderer);
			Assert::AreEqual(1, renderer.applies);
			Assert::AreEqual(std::string("everyday"), renderer.lastDisplay);

			host.SetRendererName("libplacebo");
			VideoStateComPtr sdrState = new VideoState();
			sdrState->valid = true;
			sdrState->eotf = EOTF::SDR;
			sdrState->colorspace = ColorSpace::REC_709;
			sdrState->displayMode = std::make_shared<DisplayMode>(1920, 1080, false, 24000, 1001);
			host.UpdateVideoState(sdrState);
			Assert::AreEqual(std::string("sdr"), renderer.lastDisplay);
			const int appliesAfterSdr = renderer.applies;
			Assert::AreEqual(2, appliesAfterSdr);

			// Negative control: duplicate UpdateVideoState with identical signal is a no-op.
			host.UpdateVideoState(sdrState);
			Assert::AreEqual(appliesAfterSdr, renderer.applies, L"duplicate UpdateVideoState must not re-apply");

			host.SetActualRefreshRate(59.94);
			VideoStateComPtr pqState = new VideoState();
			pqState->valid = true;
			pqState->eotf = EOTF::PQ;
			pqState->colorspace = ColorSpace::BT_2020;
			pqState->displayMode = std::make_shared<DisplayMode>(3840, 2160, false, 60000, 1001);
			host.UpdateVideoState(pqState);
			Assert::AreEqual(std::string("hdr"), renderer.lastDisplay, L"PQ at 59.94 Hz selects [vprenderer.hdr]");
			Assert::AreEqual(appliesAfterSdr + 1, renderer.applies);

			// Changing renderer away from libplacebo prevents hdr_fast even above 100 Hz.
			host.SetRendererName("evr");
			host.SetActualRefreshRate(119.88);
			Assert::AreEqual(std::string("hdr"), renderer.lastDisplay, L"renderer != libplacebo must keep [vprenderer.hdr]");

			// Switching renderer to libplacebo at 119.88 Hz activates [vprenderer.hdr_fast], and dropping refresh reverts to [vprenderer.hdr].
			host.SetRendererName("libplacebo");
			Assert::AreEqual(std::string("hdr_fast"), renderer.lastDisplay, L"PQ + 119.88 Hz + libplacebo selects [vprenderer.hdr_fast]");
			host.SetActualRefreshRate(59.94);
			Assert::AreEqual(std::string("hdr"), renderer.lastDisplay);
			host.SetActualRefreshRate(119.88);
			Assert::AreEqual(std::string("hdr_fast"), renderer.lastDisplay);
		}
	};
}
