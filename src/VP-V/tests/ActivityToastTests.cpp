// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <ConfigurationApplyPolicy.h>
#include <IRenderer.h>
#include <MainConfigSchema.h>
#include <RendererProfileConfig.h>
#include <VP-V/core/lib/ShortcutDefaults.h>
#include <VP-V/abi/VpvAbi.h>
#include <VP-V/abi/VpvActivityToastInterface.h>
#include <VP-V/core/ActivityToastModel.h>
#include <VP-V/core/FallbackPlainText.h>
#include <VP-V/gui/VpExtendedShortcuts.h>
#include <VP-V/gui/VpvActivityToast.h>
#include <VP-V/host/ProfileSchemaHooks.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/config/VpvStartupSchema.h>
#include <VP-V/modules/control/diagnostics/ActivityToastGpu.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/tests/VpLutGpuTestSupport.h>
#include <new>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <map>
#include <memory>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace ActivityToastTestsNs
{
	namespace
	{
		std::wstring ToWide(const std::string& s)
		{
			return std::wstring(s.begin(), s.end());
		}

		bool Contains(const std::string& haystack, const char* needle)
		{
			return haystack.find(needle) != std::string::npos;
		}

		bool HasEntryContaining(const std::vector<VpvActivityToast::ToastEntry>& entries, const char* needle)
		{
			for (const auto& e : entries)
				if (Contains(e.text, needle))
					return true;
			return false;
		}

		struct TempCfgFile
		{
			std::string path;

			explicit TempCfgFile(const std::string& content)
			{
				static std::atomic<uint32_t> counter{ 0 };
				char tempDir[MAX_PATH] = {};
				const DWORD len = ::GetTempPathA(MAX_PATH, tempDir);
				const uint32_t id = counter.fetch_add(1, std::memory_order_relaxed) + 1u;
				char name[128] = {};
				std::snprintf(name, sizeof(name), "vpv_activity_toast_test_%lu_%u.cfg",
					static_cast<unsigned long>(::GetCurrentProcessId()), id);
				path = (len > 0 ? std::string(tempDir, len) : std::string(".\\")) + name;
				std::ofstream out(path, std::ios::binary | std::ios::trunc);
				out << content;
			}

			~TempCfgFile()
			{
				if (!path.empty())
					::DeleteFileA(path.c_str());
			}
		};

		VpvActivityToast::LiveActivitySnapshot MakeBaselineSnapshot()
		{
			VpvActivityToast::LiveActivitySnapshot s;
			s.frameSeq = 1;
			s.active = true;
			s.originalPathway = false;
			s.activePictureAspect = 16.0 / 9.0;
			s.screenPhysicalAspect = 16.0 / 9.0;
			s.anamorphicScale = 1.0;
			s.configuredScreenActive = false;
			s.nlsMode = static_cast<uint8_t>(VpvActivityToast::NlsState::Off);
			s.sourceCropWidth = 3840;
			s.sourceCropHeight = 2160;
			s.targetCropWidth = 3840;
			s.targetCropHeight = 2160;
			s.sourceWidth = 3840;
			s.sourceHeight = 2160;
			s.displayRefreshHz = 23.976;
			s.captureRateHz = 23.976;
			s.dejudderReason = 1; // Off
			s.rebaseFactorY = 1.0;
			s.rebaseFactorX = 1.0;
			s.rebaseFade = 1.0;
			s.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Sdr);
			s.outputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Sdr);
			s.ledDriveActive = false;
			s.ledDrivingProjector = false;
			s.ledLevel = -1;
			s.ledGain = 1.0;
			VpvActivityToast::CopyFallbackHeading(s, "Fallbacks engaged: none");
			return s;
		}

		struct FakeActivityToastIface final : Vpv::IVpvActivityToast
		{
			int setCalls = 0;
			int clearCalls = 0;
			int getCalls = 0;
			int lastWidth = 0;
			int lastHeight = 0;
			int lastStride = 0;
			int lastCorner = -1;
			std::vector<uint32_t> lastData;
			bool allowSet = true;
			bool hasSnapshot = false;
			bool reportOriginalPathwayWhenEmpty = false;
			VpvActivityToast::LiveActivitySnapshot snapshot{};

			bool SetOverlay(const uint32_t* bgraData, int width, int height, int strideBytes, int corner) override
			{
				++setCalls;
				lastCorner = corner;
				if (!bgraData || width <= 0 || height <= 0)
				{
					++clearCalls;
					lastWidth = 0;
					lastHeight = 0;
					lastStride = 0;
					lastData.clear();
					return allowSet;
				}
				lastWidth = width;
				lastHeight = height;
				lastStride = strideBytes;
				lastData.assign(bgraData, bgraData + static_cast<size_t>(width) * static_cast<size_t>(height));
				return allowSet;
			}

			bool GetSnapshot(VpvActivityToast::LiveActivitySnapshot& out) const override
			{
				const_cast<FakeActivityToastIface*>(this)->getCalls += 1;
				if (!hasSnapshot)
				{
					out = {};
					out.originalPathway = reportOriginalPathwayWhenEmpty;
					return false;
				}
				out = snapshot;
				return true;
			}
		};

		class FakeToastRenderer : public IVideoRenderer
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
			double EntryLatencyMs() const override { return 0.0; }
			double ExitLatencyMs() const override { return 0.0; }
			uint64_t DroppedFrameCount() const override { return 0; }

			Vpv::IVpvActivityToast* toast = nullptr;
			int queryCount = 0;
			Vpv::ScopedExtensionProvider extensionProvider{ this, [this](const char* iid) -> void* {
				++queryCount;
				if (toast && iid && std::strcmp(iid, Vpv::IVpvActivityToast::Iid()) == 0)
					return toast;
				return nullptr;
			} };
		};

		struct FakeOverlaySlot
		{
			int tag = 0;
		};
	}

	TEST_CLASS(ActivityToastTests)
	{
	public:
		TEST_METHOD(ConfigParsingDefaultsClampingAndSchemaValidation)
		{
			// Defaults preserve existing golden/runtime behavior (activity_toast = off).
			const VpvActivityToast::Config defaults;
			Assert::IsTrue(defaults.mode == VpvActivityToast::Mode::Off);
			Assert::IsTrue(defaults.corner == VpvActivityToast::Corner::BottomLeft);
			Assert::AreEqual(4, defaults.displaySeconds);

			// Mode parsing: valid & invalid negative controls.
			VpvActivityToast::Mode mode = VpvActivityToast::Mode::Detailed;
			Assert::IsTrue(VpvActivityToast::ParseMode("off", mode) && mode == VpvActivityToast::Mode::Off);
			Assert::IsTrue(VpvActivityToast::ParseMode("  BRIEF ", mode) && mode == VpvActivityToast::Mode::Brief);
			Assert::IsTrue(VpvActivityToast::ParseMode("Detailed", mode) && mode == VpvActivityToast::Mode::Detailed);
			Assert::IsFalse(VpvActivityToast::ParseMode("on", mode));
			Assert::IsFalse(VpvActivityToast::ParseMode("verbose", mode));
			Assert::IsFalse(VpvActivityToast::ParseMode("", mode));

			// Corner parsing: valid & invalid negative controls.
			VpvActivityToast::Corner corner = VpvActivityToast::Corner::BottomRight;
			Assert::IsTrue(VpvActivityToast::ParseCorner("bottom-left", corner) && corner == VpvActivityToast::Corner::BottomLeft);
			Assert::IsTrue(VpvActivityToast::ParseCorner(" BOTTOM-RIGHT ", corner) && corner == VpvActivityToast::Corner::BottomRight);
			Assert::IsFalse(VpvActivityToast::ParseCorner("top-left", corner));
			Assert::IsFalse(VpvActivityToast::ParseCorner("bottom_left", corner));

			// Seconds parsing & clamping (1..60).
			int sec = 0;
			Assert::IsTrue(VpvActivityToast::ParseSeconds("1", sec) && sec == 1);
			Assert::IsTrue(VpvActivityToast::ParseSeconds("4", sec) && sec == 4);
			Assert::IsTrue(VpvActivityToast::ParseSeconds("60", sec) && sec == 60);
			Assert::IsFalse(VpvActivityToast::ParseSeconds("0", sec));
			Assert::IsFalse(VpvActivityToast::ParseSeconds("-1", sec));
			Assert::IsFalse(VpvActivityToast::ParseSeconds("61", sec));
			Assert::IsFalse(VpvActivityToast::ParseSeconds("4.5", sec));
			Assert::IsFalse(VpvActivityToast::ParseSeconds("abc", sec));
			Assert::AreEqual(1, VpvActivityToast::ClampSeconds(-5));
			Assert::AreEqual(1, VpvActivityToast::ClampSeconds(0));
			Assert::AreEqual(4, VpvActivityToast::ClampSeconds(4));
			Assert::AreEqual(60, VpvActivityToast::ClampSeconds(99));

			// [vpv] global key registration & sidecar vpv.cfg schema validation (Stage C: pure Bill MainConfigSchema stays untouched).
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", "activity_toast"));
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", "activity_toast_corner"));
			Assert::IsTrue(RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", "activity_toast_seconds"));
			Assert::IsFalse(RendererProfileConfig::ProfileSchemaHooks::IsKnownGlobalKey("vpv", "activity_toast_bogus"));

			{
				TempCfgFile validFile(
					"[vpv]\n"
					"activity_toast = detailed\n"
					"activity_toast_corner = bottom-right\n"
					"activity_toast_seconds = 12\n");
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(validFile.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Assert::IsTrue(Vpv::SidecarConfig::ValidateVpvConfig(cfg, err), ToWide(err).c_str());

				// Negative controls: Bill's untouched schema rejects [vpv] in VideoProcessor.cfg via
				// ValidateOwnedSections (and in VP-0079 target configs via RendererProfileConfig::Read),
				// while standalone RendererProfileConfig::Read ignores non-profile [vpv] without populating
				// any profile or VP-V setting and rejects VP-V keys inside [vprenderer.*].
				std::string ownedErr;
				Assert::IsFalse(RendererProfileConfig::ValidateOwnedSections(cfg, ownedErr),
					L"negative control: Bill's untouched ValidateOwnedSections must reject [vpv]");
				Assert::IsTrue(ownedErr.find("[vpv]") != std::string::npos, ToWide(ownedErr).c_str());
				Assert::IsFalse(MainConfigSchema::OwnsSection("vpv"),
					L"negative control: Bill's untouched MainConfigSchema must not own [vpv]");
				Assert::IsFalse(RendererProfileConfig::OwnsSection("vpv"),
					L"negative control: Bill's untouched RendererProfileConfig must not own [vpv]");

				RendererProfileConfig::Model billModel;
				std::string billErr;
				Assert::IsTrue(RendererProfileConfig::Read(cfg, billModel, billErr),
					L"Bill's untouched RendererProfileConfig::Read ignores standalone [vpv] in legacy path");
				Assert::IsTrue(billModel.profiles.empty() && billModel.groups.empty(),
					L"Bill's untouched RendererProfileConfig::Read must not populate any profile or VP-V setting from [vpv]");

				TempCfgFile targetWithVpv(
					"[vprenderer]\n"
					"quality = fast\n"
					"[vpv]\n"
					"activity_toast = detailed\n");
				ConfigFile targetCfg;
				Assert::IsTrue(targetCfg.Load(targetWithVpv.path, ConfigFile::ReadPolicy::Fresh));
				billErr.clear();
				Assert::IsFalse(RendererProfileConfig::Read(targetCfg, billModel, billErr),
					L"negative control: Bill's untouched RendererProfileConfig::Read must reject [vpv] in VP-0079 config");
				Assert::IsTrue(billErr.find("[vpv]") != std::string::npos, ToWide(billErr).c_str());

				TempCfgFile vpvKeyInProfile(
					"[vprenderer.scaling.A]\n"
					"chroma_upscale_vp = cfl\n");
				ConfigFile vpvKeyCfg;
				Assert::IsTrue(vpvKeyCfg.Load(vpvKeyInProfile.path, ConfigFile::ReadPolicy::Fresh));
				billErr.clear();
				Assert::IsFalse(RendererProfileConfig::Read(vpvKeyCfg, billModel, billErr),
					L"negative control: Bill's untouched RendererProfileConfig::Read must reject VP-V keys inside [vprenderer.*]");
				Assert::IsFalse(billErr.empty());

				VpvActivityToast::Config parsed;
				Assert::IsTrue(VpvGui::ReadActivityToastConfig(cfg, parsed, err), ToWide(err).c_str());
				Assert::IsTrue(parsed.mode == VpvActivityToast::Mode::Detailed);
				Assert::IsTrue(parsed.corner == VpvActivityToast::Corner::BottomRight);
				Assert::AreEqual(12, parsed.displaySeconds);
			}
			{
				// Negative control: invalid mode rejected by BOTH VP-V schema & GUI reader.
				TempCfgFile badFile(
					"[vpv]\n"
					"activity_toast = always\n");
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(badFile.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(cfg, err), L"invalid activity_toast mode must fail validation");
				VpvActivityToast::Config parsed;
				Assert::IsFalse(VpvGui::ReadActivityToastConfig(cfg, parsed, err));
				Assert::IsTrue(parsed.mode == VpvActivityToast::Mode::Off, L"invalid mode must retain safe Off default");
			}
			{
				// Negative control: invalid corner rejected by BOTH VP-V schema & GUI reader.
				TempCfgFile badCorner(
					"[vpv]\n"
					"activity_toast_corner = top-left\n");
				ConfigFile cfg;
				Assert::IsTrue(cfg.Load(badCorner.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(cfg, err), L"invalid activity_toast_corner must fail validation");
				VpvActivityToast::Config parsed;
				Assert::IsFalse(VpvGui::ReadActivityToastConfig(cfg, parsed, err));
				Assert::IsTrue(parsed.corner == VpvActivityToast::Corner::BottomLeft, L"invalid corner must retain safe BottomLeft default");
			}
			{
				// Negative controls: out-of-range seconds (0 and 61) rejected.
				TempCfgFile badSecZero(
					"[vpv]\n"
					"activity_toast_seconds = 0\n");
				ConfigFile cfgZero;
				Assert::IsTrue(cfgZero.Load(badSecZero.path, ConfigFile::ReadPolicy::Fresh));
				std::string err;
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(cfgZero, err), L"seconds == 0 must fail validation");

				TempCfgFile badSecHigh(
					"[vpv]\n"
					"activity_toast_seconds = 61\n");
				ConfigFile cfgHigh;
				Assert::IsTrue(cfgHigh.Load(badSecHigh.path, ConfigFile::ReadPolicy::Fresh));
				Assert::IsFalse(Vpv::SidecarConfig::ValidateVpvConfig(cfgHigh, err), L"seconds > 60 must fail validation");
			}

			// Live apply policy: VP-V's Vpv::ApplyPolicy::ClassifyChanges classifies [vpv] activity_toast*
			// as ApplyInterface (live apply, no renderer restart), while Bill's host classifier stays untouched.
			const std::vector<ConfigurationApplyPolicy::Change> toastChanges = {
				{ "vpv", "activity_toast" },
				{ "vpv", "activity_toast_corner" },
				{ "vpv", "activity_toast_seconds" }
			};
			Assert::IsTrue(
				Vpv::ApplyPolicy::ClassifyChanges(toastChanges, false) == ConfigurationApplyPolicy::Action::ApplyInterface,
				L"Vpv::ApplyPolicy::ClassifyChanges must classify [vpv] activity_toast* as ApplyInterface");
			for (const auto& single : toastChanges)
			{
				Assert::IsTrue(
					Vpv::ApplyPolicy::ClassifyChanges({ single }, false) == ConfigurationApplyPolicy::Action::ApplyInterface,
					ToWide("single [vpv] key must classify as ApplyInterface: " + single.key).c_str());
			}
			// Negative control: Bill's host ConfigurationApplyPolicy::ClassifyChanges does not know VP-V [vpv] UI keys.
			Assert::IsTrue(
				ConfigurationApplyPolicy::ClassifyChanges(toastChanges, false) == ConfigurationApplyPolicy::Action::SaveOnly,
				L"negative control: Bill's untouched host classifier must return SaveOnly for [vpv] activity_toast*");
		}

		TEST_METHOD(ShortcutOptionBCommandIdChordCollisionAndDispatch)
		{
			// Command ID strictly inside VP-V reserved range 33206..33299.
			Assert::AreEqual(33210u, static_cast<unsigned>(ID_COMMAND_ACTIVITY_TOAST_TOGGLE));
			Assert::IsTrue(ID_COMMAND_ACTIVITY_TOAST_TOGGLE >= 33206u && ID_COMMAND_ACTIVITY_TOAST_TOGGLE <= 33299u);
			Assert::IsTrue(VpvShortcuts::IsVpCommand(ID_COMMAND_ACTIVITY_TOAST_TOGGLE));

			// Option B default lookup inside src/VP-V/ (zero edits in ShortcutDefaults.h).
			const VpvShortcuts::VpDefault* def = VpvShortcuts::FindVpDefault("toggle_activity_toast");
			Assert::IsNotNull(def);
			Assert::AreEqual(std::string("Ctrl+Alt+T"), std::string(def->chord));
			Assert::IsFalse(def->rendererSpecific);
			Assert::IsNull(VpvShortcuts::FindVpDefault("not_a_vp_shortcut"), L"negative control: unknown key returns null");

			// SH7 compliance: chord requires BOTH Ctrl and Alt modifiers.
			ACCEL acc{};
			Assert::IsTrue(StateReportSettings::TryParseChord(def->chord, acc));
			Assert::IsTrue((acc.fVirt & FCONTROL) != 0 && (acc.fVirt & FALT) != 0,
				L"Ctrl+Alt+T must carry both Ctrl and Alt modifiers (SH7)");

			// Zero collision against ALL ShortcutDefaults.h defaults and reserved shortcuts.
			std::string toastCanonical;
			Assert::IsTrue(RendererProfileConfig::CanonicalizeKeyChord(def->chord, toastCanonical));
			for (const ShortcutDefault& entry : kShortcutDefaults)
			{
				if (entry.chord[0] == '\0')
					continue;
				std::string existing;
				Assert::IsTrue(RendererProfileConfig::CanonicalizeKeyChord(entry.chord, existing));
				Assert::AreNotEqual(existing, toastCanonical,
					ToWide(std::string("Ctrl+Alt+T collided with ShortcutDefaults key ") + entry.key).c_str());
			}
			for (const ReservedShortcut& reserved : kReservedShortcuts)
			{
				std::string existing;
				Assert::IsTrue(RendererProfileConfig::CanonicalizeKeyChord(reserved.chord, existing));
				Assert::AreNotEqual(existing, toastCanonical,
					ToWide(std::string("Ctrl+Alt+T collided with reserved chord ") + reserved.owner).c_str());
			}

			// Merge() keeps legacy order unchanged; MergeAll() inserts toggle_activity_toast right after toggle_stats_overlay.
			struct HostDef { const char* configKey; WORD command; };
			const HostDef hostWithAnchor[] = {
				{ "auto_set", 100 },
				{ "toggle_stats_overlay", 101 },
				{ "config_editor", 102 }
			};
			const auto legacyMerged = VpvShortcuts::Merge(hostWithAnchor);
			const auto allMerged = VpvShortcuts::MergeAll(hostWithAnchor);
			Assert::AreEqual(legacyMerged.size() + 1, allMerged.size());
			size_t statsIdx = allMerged.size();
			size_t toastIdx = allMerged.size();
			for (size_t i = 0; i < allMerged.size(); ++i)
			{
				if (std::strcmp(allMerged[i].configKey, "toggle_stats_overlay") == 0)
					statsIdx = i;
				if (std::strcmp(allMerged[i].configKey, "toggle_activity_toast") == 0)
					toastIdx = i;
			}
			Assert::IsTrue(statsIdx < allMerged.size(), L"anchor toggle_stats_overlay must be present");
			Assert::AreEqual(statsIdx + 1, toastIdx,
				L"toggle_activity_toast must be anchored immediately after toggle_stats_overlay");
			Assert::AreEqual(static_cast<unsigned>(ID_COMMAND_ACTIVITY_TOAST_TOGGLE), static_cast<unsigned>(allMerged[toastIdx].command));

			// Fallback when anchor is absent: appends at end cleanly.
			const HostDef hostNoAnchor[] = {
				{ "auto_set", 100 },
				{ "config_editor", 102 }
			};
			const auto appended = VpvShortcuts::MergeAll(hostNoAnchor);
			Assert::AreEqual(std::string("toggle_activity_toast"), std::string(appended.back().configKey));

			// ShortcutGlobalActionsValid accepts toggle_activity_toast and rejects unknown actions.
			std::string unknown;
			Assert::IsTrue(MainConfigSchema::ShortcutGlobalActionsValid("toggle_activity_toast", unknown));
			Assert::IsFalse(MainConfigSchema::ShortcutGlobalActionsValid("toggle_activity_toast,bogus_key", unknown));
			Assert::AreEqual(std::string("bogus_key"), unknown);

			// DispatchExtendedCommand routes ID_COMMAND_ACTIVITY_TOAST_TOGGLE and ignores non-extended command IDs.
			int toggleCount = 0;
			const auto toggleFn = [&toggleCount] { ++toggleCount; };
			Assert::IsTrue(VpvShortcuts::DispatchExtendedCommand(ID_COMMAND_ACTIVITY_TOAST_TOGGLE, toggleFn));
			Assert::AreEqual(1, toggleCount);
			Assert::IsFalse(VpvShortcuts::DispatchExtendedCommand(ID_COMMAND_VP_FIRST - 1u, toggleFn));
			Assert::IsFalse(VpvShortcuts::DispatchExtendedCommand(ID_COMMAND_STATE_REPORT, toggleFn));
			Assert::AreEqual(1, toggleCount);

			// Mode cycling: Off -> Brief -> Detailed -> Off.
			Assert::IsTrue(VpvActivityToast::CycleMode(VpvActivityToast::Mode::Off) == VpvActivityToast::Mode::Brief);
			Assert::IsTrue(VpvActivityToast::CycleMode(VpvActivityToast::Mode::Brief) == VpvActivityToast::Mode::Detailed);
			Assert::IsTrue(VpvActivityToast::CycleMode(VpvActivityToast::Mode::Detailed) == VpvActivityToast::Mode::Off);
		}

		TEST_METHOD(EdgeDetectionDebounceAndSingleFrameChatterNegativeControl)
		{
			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Detailed;
			cfg.displaySeconds = 4;

			// Paired same-input negative control (Rule 3): unprotected Model(1) vs debounced Model(2)
			// on the EXACT SAME 1-frame transient spike sequence.
			VpvActivityToast::Model unprotectedModel(1);
			VpvActivityToast::Model model(2);
			unprotectedModel.SetConfig(cfg);
			model.SetConfig(cfg);

			const auto base = MakeBaselineSnapshot();
			Assert::IsFalse(unprotectedModel.Observe(base, 1000, &FallbackPlainText::FormatHeadingNotice));
			Assert::IsFalse(model.Observe(base, 1000, &FallbackPlainText::FormatHeadingNotice));
			Assert::IsTrue(model.HasBaseline());
			Assert::AreEqual(static_cast<size_t>(0), model.Entries().size());

			auto spike = base;
			spike.frameSeq = 2;
			spike.activePictureAspect = 2.39;
			spike.displayRefreshHz = 60.0;
			spike.rebaseFactorY = 0.5;
			spike.subtitleDetected = true;
			spike.nlsMode = static_cast<uint8_t>(VpvActivityToast::NlsState::Active);

			// Unprotected (1-sample) fires falsely on the 1-frame spike; debounced (2-sample) stays silent.
			Assert::IsTrue(unprotectedModel.Observe(spike, 1100, &FallbackPlainText::FormatHeadingNotice),
				L"same-input negative control: unprotected 1-sample model must fire on 1-frame transient spike");
			Assert::IsTrue(unprotectedModel.Entries().size() >= 4);
			Assert::IsFalse(model.Observe(spike, 1100, &FallbackPlainText::FormatHeadingNotice),
				L"debounced 2-sample model must not trigger a toast on a 1-frame transient spike");

			auto returned = base;
			returned.frameSeq = 3;
			unprotectedModel.Observe(returned, 1200, &FallbackPlainText::FormatHeadingNotice);
			Assert::IsFalse(model.Observe(returned, 1200, &FallbackPlainText::FormatHeadingNotice));
			Assert::AreEqual(static_cast<size_t>(0), model.Entries().size(),
				L"1-frame chatter returning to baseline must produce 0 toasts in debounced model");

			// Rate-agnostic proportional refresh threshold (0.5 / 1001 ~= 499.5 ppm):
			// rejects sub-100 ppm jitter at BOTH low and high rates while cleanly separating N vs N*1000/1001.
			Assert::IsTrue(VpvActivityToast::RatesWithinTolerance(23.976, 23.976 + 0.004));
			Assert::IsFalse(VpvActivityToast::RatesWithinTolerance(23.976, 24.000));
			Assert::IsTrue(VpvActivityToast::RatesWithinTolerance(120.0, 120.012)); // 100 ppm jitter at 120 Hz
			Assert::IsFalse(VpvActivityToast::RatesWithinTolerance(119.88, 120.00)); // true 1000/1001 step at 120 Hz

			for (int i = 0; i < 10; ++i)
			{
				auto jitter = base;
				jitter.frameSeq = static_cast<uint64_t>(4 + i);
				jitter.displayRefreshHz = 23.976 + 0.004;
				Assert::IsFalse(model.Observe(jitter, static_cast<uint64_t>(1300 + i * 50), &FallbackPlainText::FormatHeadingNotice));
			}
			Assert::AreEqual(static_cast<size_t>(0), model.Entries().size(),
				L"sub-threshold refresh jitter must not trigger a refresh toast");

			// Positive control: 23.976 -> 24.000 Hz held for 2 consecutive samples -> emits clean plain-English toast.
			auto hz24 = base;
			hz24.frameSeq = 20;
			hz24.displayRefreshHz = 24.000;
			Assert::IsFalse(model.Observe(hz24, 2000, &FallbackPlainText::FormatHeadingNotice));
			hz24.frameSeq = 21;
			Assert::IsTrue(model.Observe(hz24, 2100, &FallbackPlainText::FormatHeadingNotice));
			Assert::AreEqual(static_cast<size_t>(1), model.Entries().size());
			Assert::AreEqual(std::string("Display refresh: 23.976 Hz -> 24 Hz"), model.Entries().back().text);

			// Positive control: 59.94 -> 60.00 Hz and 119.88 -> 120.00 Hz separation + high-rate jitter rejection.
			auto hz5994 = hz24;
			hz5994.displayRefreshHz = 59.94;
			model.Observe(hz5994, 2200);
			Assert::IsTrue(model.Observe(hz5994, 2300));
			Assert::AreEqual(std::string("Display refresh: 24 Hz -> 59.94 Hz"), model.Entries().back().text);

			auto hz60 = hz5994;
			hz60.displayRefreshHz = 60.00;
			model.Observe(hz60, 2400);
			Assert::IsTrue(model.Observe(hz60, 2500));
			Assert::AreEqual(std::string("Display refresh: 59.94 Hz -> 60 Hz"), model.Entries().back().text);

			auto hz11988 = hz60;
			hz11988.displayRefreshHz = 119.88;
			model.Observe(hz11988, 2600);
			Assert::IsTrue(model.Observe(hz11988, 2700));
			Assert::AreEqual(std::string("Display refresh: 60 Hz -> 119.88 Hz"), model.Entries().back().text);

			model.Clear();
			for (int i = 0; i < 6; ++i)
			{
				auto hiJitter = hz11988;
				hiJitter.displayRefreshHz = 119.88 + 0.012; // 100 ppm jitter at ~120 Hz
				Assert::IsFalse(model.Observe(hiJitter, static_cast<uint64_t>(2800 + i * 50)));
			}
			Assert::AreEqual(static_cast<size_t>(0), model.Entries().size(),
				L"100 ppm measurement jitter at 120 Hz must be rejected by proportional threshold");

			auto hz120 = hz11988;
			hz120.displayRefreshHz = 120.00;
			model.Observe(hz120, 3200);
			Assert::IsTrue(model.Observe(hz120, 3300));
			Assert::AreEqual(std::string("Display refresh: 119.88 Hz -> 120 Hz"), model.Entries().back().text);
		}

		TEST_METHOD(AllSignalGroupsEmitPlainEnglishTransitions)
		{
			VpvActivityToast::Model model(2);
			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Detailed;
			cfg.displaySeconds = 10;
			model.SetConfig(cfg);

			auto snap = MakeBaselineSnapshot();
			uint64_t t = 1000;
			auto commit = [&](const VpvActivityToast::LiveActivitySnapshot& next)
			{
				model.Observe(next, t, &FallbackPlainText::FormatHeadingNotice);
				t += 100;
				return model.Observe(next, t, &FallbackPlainText::FormatHeadingNotice);
			};

			// Establish baseline.
			model.Observe(snap, t, &FallbackPlainText::FormatHeadingNotice);
			t += 100;

			// 1. Lens / Aspect / Screen / Anamorphic / NLS / Active Crop
			snap.activePictureAspect = 2.39;
			Assert::IsTrue(commit(snap));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Aspect: 2.39:1"));

			snap.anamorphicScale = 1.33;
			snap.configuredScreenActive = true;
			snap.screenPhysicalAspect = 2.39;
			snap.nlsMode = static_cast<uint8_t>(VpvActivityToast::NlsState::Active);
			snap.sourceCropWidth = 3840;
			snap.sourceCropHeight = 1600;
			snap.targetCropWidth = 3840;
			snap.targetCropHeight = 2160;
			Assert::IsTrue(commit(snap));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Anamorphic lens: 1.33x"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Screen: 2.39:1"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "NLS: active"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Active crop: 3840x1600 -> 3840x2160"));
			model.Clear();

			// 2. Subtitles: detected -> moved up -> moved down from top bar -> cleared
			snap.subtitleDetected = true;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Subtitles: detected"), model.Entries().back().text);

			snap.subtitleMoved = true;
			snap.subtitleDeltaY = -140;
			snap.subtitleFromTopBar = false;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Subtitles: moved up 140 px into picture"), model.Entries().back().text);

			snap.subtitleDeltaY = 96;
			snap.subtitleFromTopBar = true;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Subtitles: moved down 96 px from top bar"), model.Entries().back().text);

			snap.subtitleDetected = false;
			snap.subtitleMoved = false;
			snap.subtitleDeltaY = 0;
			snap.subtitleFromTopBar = false;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Subtitles: cleared"), model.Entries().back().text);
			model.Clear();

			// 3. Cadence & De-judder
			snap.pulldownAcquiring = true;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Cadence: acquiring film lock"), model.Entries().back().text);

			snap.pulldownAcquiring = false;
			snap.pulldownFilmHz = 23.976;
			snap.dejudderReason = 0; // Active
			snap.dejudderActive = true;
			Assert::IsTrue(commit(snap));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Cadence: 23.976 Hz film locked"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "De-judder: active"));

			snap.pulldownFilmHz = 0.0;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Cadence: film lock released"), model.Entries().back().text);
			model.Clear();

			// 4. Source Re-base & Warmup
			snap.rebaseWarmupPending = true;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Re-base: warming up shaders"), model.Entries().back().text);

			snap.rebaseWarmupPending = false;
			snap.rebaseFactorY = 0.50;
			snap.rebaseFactorX = 0.50;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Re-base: engaged 0.50x"), model.Entries().back().text);

			snap.rebaseFactorY = 0.75;
			snap.rebaseFactorX = 0.50;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Re-base: engaged 0.75x x 0.50x"), model.Entries().back().text);

			snap.rebaseFactorY = 1.0;
			snap.rebaseFactorX = 1.0;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Re-base: released (native)"), model.Entries().back().text);
			model.Clear();

			// 5. Resync & DV Relatch monotonic discrete counters (immediate on increment, no 2-frame delay)
			snap.resyncSeq = 1;
			snap.dvRelatchCount = 1;
			Assert::IsTrue(model.Observe(snap, t, &FallbackPlainText::FormatHeadingNotice));
			t += 100;
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Resync: stream re-latched"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Dolby Vision: metadata re-latched"));
			model.Clear();

			// 6. Dolby Vision tunnel / mapping / handoff & HDR
			snap.dvTunnelActive = true;
			snap.dvVpMapping = true;
			snap.dvDolbyStyle = true;
			snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::DolbyVision);
			Assert::IsTrue(commit(snap));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Dolby Vision: tunnel locked (VP Dolby-style)"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Signal: Dolby Vision"));

			snap.dvTunnelHandedOff = true;
			snap.inputHdrMode = static_cast<uint8_t>(VpvActivityToast::HdrMode::Pq);
			snap.hdrInferred = true;
			Assert::IsTrue(commit(snap));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Dolby Vision: handed off to HDR10 path"));
			Assert::IsTrue(HasEntryContaining(model.Entries(), "Signal: HDR10 (PQ) (inferred)"));
			model.Clear();

			// 7. LED Dynamic Drive (active, 5% level step, dry-run, off)
			snap.ledDriveActive = true;
			snap.ledDrivingProjector = true;
			snap.ledLevel = 80;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Dynamic Drive: active (80%)"), model.Entries().back().text);

			snap.ledLevel = 60;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Dynamic Drive: LED 60%"), model.Entries().back().text);

			snap.ledDrivingProjector = false;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Dynamic Drive: dry-run (60%)"), model.Entries().back().text);

			snap.ledDriveActive = false;
			Assert::IsTrue(commit(snap));
			Assert::AreEqual(std::string("Dynamic Drive: off"), model.Entries().back().text);
			model.Clear();

			// 8. Fallbacks: plain-English translation via FallbackPlainText::FormatHeadingNotice
			VpvActivityToast::CopyFallbackHeading(snap, "Fallbacks engaged: dither (libplacebo dither)");
			Assert::IsTrue(model.Observe(snap, t, &FallbackPlainText::FormatHeadingNotice));
			Assert::AreEqual(static_cast<size_t>(1), model.Entries().size());
			Assert::IsTrue(Contains(model.Entries().back().text, "Fallback: The smooth-gradient dither was replaced"),
				ToWide(model.Entries().back().text).c_str());
		}

		TEST_METHOD(VerbosityFilteringOffBriefAndDetailedMatrix)
		{
			VpvActivityToast::Model offModel(2);
			VpvActivityToast::Model briefModel(2);
			VpvActivityToast::Model detailedModel(2);

			VpvActivityToast::Config cOff, cBrief, cDetailed;
			cOff.mode = VpvActivityToast::Mode::Off;
			cBrief.mode = VpvActivityToast::Mode::Brief;
			cDetailed.mode = VpvActivityToast::Mode::Detailed;
			offModel.SetConfig(cOff);
			briefModel.SetConfig(cBrief);
			detailedModel.SetConfig(cDetailed);

			auto snap = MakeBaselineSnapshot();
			snap.ledDriveActive = true;
			snap.ledDrivingProjector = true;
			snap.ledLevel = 80;

			auto feedAll = [&](const VpvActivityToast::LiveActivitySnapshot& s, uint64_t ts)
			{
				offModel.Observe(s, ts, &FallbackPlainText::FormatHeadingNotice);
				briefModel.Observe(s, ts, &FallbackPlainText::FormatHeadingNotice);
				detailedModel.Observe(s, ts, &FallbackPlainText::FormatHeadingNotice);
			};

			// Baseline
			feedAll(snap, 1000);

			// Detailed-only signals: subtitle shift, active crop tweak, de-judder reason, resync, DV relatch, LED level step.
			snap.subtitleDetected = true;
			snap.subtitleMoved = true;
			snap.subtitleDeltaY = -120;
			snap.sourceCropHeight = 2000;
			snap.dejudderReason = 0;
			snap.resyncSeq = 1;
			snap.dvRelatchCount = 1;
			snap.ledLevel = 65;
			feedAll(snap, 1100);
			feedAll(snap, 1200);

			Assert::AreEqual(static_cast<size_t>(0), offModel.Entries().size(), L"Off mode must emit zero entries");
			Assert::AreEqual(static_cast<size_t>(0), briefModel.Entries().size(),
				L"Brief mode must suppress detailed-only signals (subtitles, crop tweak, de-judder, resync, LED step)");
			Assert::IsTrue(detailedModel.Entries().size() >= 4,
				L"Paired positive control: Detailed mode must emit those transitions on the exact same inputs");

			// Major lock signals: refresh change + rebase engaged + fallback -> emitted in BOTH Brief and Detailed, NEVER in Off.
			detailedModel.Clear();
			snap.displayRefreshHz = 60.0;
			snap.rebaseFactorY = 0.50;
			snap.rebaseFactorX = 0.50;
			VpvActivityToast::CopyFallbackHeading(snap, "Fallbacks engaged: BTB/WTW (clipping)");
			feedAll(snap, 1300);
			feedAll(snap, 1400);

			Assert::AreEqual(static_cast<size_t>(0), offModel.Entries().size(), L"Off mode must remain silent even on major locks/fallbacks");
			Assert::IsTrue(HasEntryContaining(briefModel.Entries(), "Display refresh:"));
			Assert::IsTrue(HasEntryContaining(briefModel.Entries(), "Re-base: engaged 0.50x"));
			Assert::IsTrue(HasEntryContaining(briefModel.Entries(), "Fallback:"));
			Assert::AreEqual(briefModel.Entries().size(), detailedModel.Entries().size());
		}

		TEST_METHOD(StackCapIndependentFadeOutAndExpiry)
		{
			VpvActivityToast::Model model(1);
			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Brief;
			cfg.displaySeconds = 2; // 2000 ms total -> 1500 ms hold + 500 ms fade
			model.SetConfig(cfg);

			// Push 6 distinct notices -> stack strictly capped at kMaxVisibleEntries (4) newest.
			for (int i = 1; i <= 6; ++i)
				Assert::IsTrue(model.PushNotice(VpvActivityToast::Category::System, "Notice " + std::to_string(i), 1000));
			Assert::AreEqual(VpvActivityToast::kMaxVisibleEntries, model.Entries().size());
			Assert::AreEqual(std::string("Notice 3"), model.Entries()[0].text);
			Assert::AreEqual(std::string("Notice 6"), model.Entries()[3].text);

			// Consecutive duplicate refreshes expiry without duplicating.
			const size_t countBefore = model.Entries().size();
			const uint64_t expBefore = model.Entries().back().expiresMs;
			Assert::IsTrue(model.PushNotice(VpvActivityToast::Category::System, "Notice 6", 1500));
			Assert::AreEqual(countBefore, model.Entries().size());
			Assert::IsTrue(model.Entries().back().expiresMs > expBefore);

			// Independent staggered hold & fade-out alpha [0..1].
			model.Clear();
			model.PushNotice(VpvActivityToast::Category::LensAspect, "First", 0);
			model.PushNotice(VpvActivityToast::Category::CadenceRefresh, "Second", 1500);

			// At t=1499: both still in hold window (alpha == 1.0).
			model.Tick(1499);
			Assert::AreEqual(static_cast<size_t>(2), model.Entries().size());
			Assert::AreEqual(1.0f, model.Entries()[0].alpha, 0.001f);
			Assert::AreEqual(1.0f, model.Entries()[1].alpha, 0.001f);

			// At t=1750: First is halfway through 500 ms fade (~0.5), Second still at 1.0.
			Assert::IsTrue(model.Tick(1750));
			Assert::AreEqual(static_cast<size_t>(2), model.Entries().size());
			Assert::AreEqual(0.5f, model.Entries()[0].alpha, 0.02f);
			Assert::AreEqual(1.0f, model.Entries()[1].alpha, 0.001f);

			// At t=2000: First expires, Second remains full opacity.
			Assert::IsTrue(model.Tick(2000));
			Assert::AreEqual(static_cast<size_t>(1), model.Entries().size());
			Assert::AreEqual(std::string("Second"), model.Entries()[0].text);
			Assert::AreEqual(1.0f, model.Entries()[0].alpha, 0.001f);

			// At t=3250: Second is mid-fade (~0.5).
			Assert::IsTrue(model.Tick(3250));
			Assert::AreEqual(0.5f, model.Entries()[0].alpha, 0.02f);

			// At t=3500: Second expires, stack empty.
			Assert::IsTrue(model.Tick(3500));
			Assert::IsFalse(model.HasVisibleEntries());
			Assert::IsFalse(model.Tick(3550), L"idle Tick with empty stack must return false");
		}

		TEST_METHOD(BottomLeftBottomRightAnamorphicAndRetryPlacementMath)
		{
			// 1. Standard 16:9 4K bottom-left vs bottom-right symmetry.
			VpvActivityToast::PlacementInput bl;
			bl.outputRect = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			bl.screenRect = bl.outputRect;
			bl.pictureRect = bl.outputRect;
			bl.bitmapWidth = 420;
			bl.bitmapHeight = 80;
			bl.corner = VpvActivityToast::Corner::BottomLeft;
			bl.anamorphicScale = 1.0;
			bl.scaleOsd = false;

			const auto resBl = VpvActivityToast::ComputePlacement(bl);
			Assert::IsTrue(resBl.valid);
			Assert::IsFalse(resBl.clamped);
			Assert::IsTrue(resBl.dstRect.left >= bl.pictureRect.left && resBl.dstRect.right <= bl.pictureRect.right);
			Assert::IsTrue(resBl.dstRect.top >= bl.pictureRect.top && resBl.dstRect.bottom <= bl.pictureRect.bottom);
			Assert::IsTrue(resBl.dstRect.left < 200.0f, L"bottom-left must sit near left edge");
			Assert::IsTrue(resBl.dstRect.bottom > 2000.0f, L"bottom-left must sit near bottom edge");

			auto br = bl;
			br.corner = VpvActivityToast::Corner::BottomRight;
			const auto resBr = VpvActivityToast::ComputePlacement(br);
			Assert::IsTrue(resBr.valid);
			Assert::AreEqual(resBl.dstRect.top, resBr.dstRect.top, 0.01f);
			Assert::AreEqual(resBl.dstRect.bottom, resBr.dstRect.bottom, 0.01f);
			Assert::AreEqual(resBl.dstRect.Width(), resBr.dstRect.Width(), 0.01f);
			Assert::AreEqual(3840.0f - resBl.dstRect.left, resBr.dstRect.right, 0.01f);

			// 2. Anamorphic lens (1.33x): horizontal width and horizontal inset scale inversely by 1/1.33.
			auto ana = bl;
			ana.anamorphicScale = 1.33;
			ana.scaleOsd = true;
			const auto resAna = VpvActivityToast::ComputePlacement(ana);
			Assert::IsTrue(resAna.valid);
			Assert::AreEqual(resBl.dstRect.Width() / 1.33f, resAna.dstRect.Width(), 0.5f);
			Assert::AreEqual(resBl.dstRect.left / 1.33f, resAna.dstRect.left, 0.5f);
			Assert::AreEqual(resBl.dstRect.Height(), resAna.dstRect.Height(), 0.5f);

			// 3. CIH 2.39:1 screen with pillarboxed 16:9 picture: toast strictly inside visiblePicture.
			VpvActivityToast::PlacementInput cih;
			cih.outputRect = { 0.0f, 0.0f, 3840.0f, 2160.0f };
			cih.screenRect = { 0.0f, 276.0f, 3840.0f, 1884.0f };
			cih.pictureRect = { 492.0f, 276.0f, 3348.0f, 1884.0f };
			cih.bitmapWidth = 420;
			cih.bitmapHeight = 80;
			cih.corner = VpvActivityToast::Corner::BottomRight;
			cih.scaleOsd = true;
			cih.screenHeight = 1608.0f;
			const auto resCih = VpvActivityToast::ComputePlacement(cih);
			Assert::IsTrue(resCih.valid);
			Assert::IsTrue(resCih.dstRect.left >= cih.pictureRect.left - 0.01f);
			Assert::IsTrue(resCih.dstRect.right <= cih.pictureRect.right + 0.01f);
			Assert::IsTrue(resCih.dstRect.top >= cih.pictureRect.top - 0.01f);
			Assert::IsTrue(resCih.dstRect.bottom <= cih.pictureRect.bottom + 0.01f);

			// 4. Tiny viewport clamps cleanly inside visiblePicture with continuous inset clamp.
			VpvActivityToast::PlacementInput tiny;
			tiny.outputRect = { 0.0f, 0.0f, 200.0f, 90.0f };
			tiny.screenRect = tiny.outputRect;
			tiny.pictureRect = tiny.outputRect;
			tiny.bitmapWidth = 500;
			tiny.bitmapHeight = 160;
			const auto resTiny = VpvActivityToast::ComputePlacement(tiny);
			Assert::IsTrue(resTiny.valid);
			Assert::IsTrue(resTiny.clamped);
			Assert::IsTrue(resTiny.dstRect.left >= 0.0f && resTiny.dstRect.right <= 200.0f);
			Assert::IsTrue(resTiny.dstRect.top >= 0.0f && resTiny.dstRect.bottom <= 90.0f);

			// 5. Invalid picture rect falls back cleanly to visibleScreen.
			VpvActivityToast::PlacementInput fallback = bl;
			fallback.pictureRect = { 0.0f, 0.0f, 0.0f, 0.0f };
			const auto resFallback = VpvActivityToast::ComputePlacement(fallback);
			Assert::IsTrue(resFallback.valid);
			Assert::IsTrue(resFallback.usedScreenFallback);

			// 6. NLS retry placement recomputation (HIGH-1): handles overlayCount == 0 (overlaysStripped == false)
			// when linearFallbackCrop shrinks the destination crop!
			Vpv::Diagnostics::ActivityToastGpu::RetryGeometry geom;
			geom.lastPicL = 0.0f; geom.lastPicT = 0.0f; geom.lastPicR = 3840.0f; geom.lastPicB = 2160.0f;
			geom.outL = 0.0f; geom.outT = 0.0f; geom.outR = 3840.0f; geom.outB = 2160.0f;
			geom.scrL = 0.0f; geom.scrT = 0.0f; geom.scrR = 3840.0f; geom.scrB = 2160.0f;
			geom.screenHeight = 2160.0f;
			geom.anamorphicScale = 1.0;
			geom.scaleOsd = false;
			geom.texWidth = 420;
			geom.texHeight = 80;
			geom.corner = static_cast<int>(VpvActivityToast::Corner::BottomLeft);

			// (a) Unchanged crop & overlays still attached -> no-op.
			const auto noChange = Vpv::Diagnostics::ActivityToastGpu::RecomputeRetryPlacement(
				geom, false, 0.0f, 0.0f, 3840.0f, 2160.0f);
			Assert::IsFalse(noChange.updated);
			Assert::IsFalse(noChange.stripToast);

			// (b) overlaysStripped == false (overlayCount == 0 retry kept mergedOverlays), BUT crop shrank to
			// linearFallbackCrop [0, 276, 3840, 1884] -> MUST recompute dstRect inside the new crop!
			const auto shrunk = Vpv::Diagnostics::ActivityToastGpu::RecomputeRetryPlacement(
				geom, false, 0.0f, 276.0f, 3840.0f, 1884.0f);
			Assert::IsTrue(shrunk.updated, L"NLS retry crop change must recompute placement even when overlays were not stripped");
			Assert::IsFalse(shrunk.stripToast);
			Assert::IsTrue(shrunk.dstT >= 276.0f - 0.01f && shrunk.dstB <= 1884.0f + 0.01f,
				L"recomputed toast rect must sit strictly inside linearFallbackCrop");
			Assert::IsTrue(shrunk.dstB < 1884.0f, L"toast bottom must move up from 2160 into 1884 crop");

			// (c) overlaysStripped == true with same crop -> MUST update to re-attach 5th overlay.
			const auto reattach = Vpv::Diagnostics::ActivityToastGpu::RecomputeRetryPlacement(
				geom, true, 0.0f, 276.0f, 3840.0f, 1884.0f);
			Assert::IsTrue(reattach.updated);
			Assert::IsFalse(reattach.stripToast);

			// (d) Degenerate output/screen/picture geometry -> MUST strip toast cleanly instead of keeping stale coords.
			Vpv::Diagnostics::ActivityToastGpu::RetryGeometry invalidGeom = geom;
			invalidGeom.outR = 0.0f; invalidGeom.outB = 0.0f;
			invalidGeom.scrR = 0.0f; invalidGeom.scrB = 0.0f;
			const auto stripped = Vpv::Diagnostics::ActivityToastGpu::RecomputeRetryPlacement(
				invalidGeom, false, 0.0f, 0.0f, 0.0f, 0.0f);
			Assert::IsTrue(stripped.stripToast, L"invalid retry geometry must instruct caller to strip toast");
			Assert::IsFalse(stripped.updated);
		}

		TEST_METHOD(GdiPremultipliedBgraRasterizationAndSwizzle)
		{
			// Empty entries -> returns false (zero GDI surface allocation).
			std::vector<uint32_t> bgra;
			int w = -1, h = -1, stride = -1;
			Assert::IsFalse(VpvGui::RasterizeActivityToastBgra({}, bgra, w, h, stride));
			Assert::IsTrue(bgra.empty());

			// Two-row stack: row 0 full opacity (CadenceRefresh green accent), row 1 half-faded (Fallback red-amber accent).
			std::vector<VpvActivityToast::ToastEntry> entries(2);
			entries[0].id = 1;
			entries[0].category = VpvActivityToast::Category::CadenceRefresh;
			entries[0].text = "Cadence: 23.976 Hz film locked";
			entries[0].alpha = 1.0f;
			entries[1].id = 2;
			entries[1].category = VpvActivityToast::Category::Fallback;
			entries[1].text = "Fallback: standard dither active";
			entries[1].alpha = 0.5f;

			Assert::IsTrue(VpvGui::RasterizeActivityToastBgra(entries, bgra, w, h, stride));
			Assert::IsTrue(w >= 180 && h >= 40);
			Assert::AreEqual(w * 4, stride);
			Assert::AreEqual(static_cast<size_t>(w) * static_cast<size_t>(h), bgra.size());

			// Verify premultiplied alpha invariant (B <= A, G <= A, R <= A) across EVERY texel,
			// row peak alphas (~224 and ~112), bright foreground text pixels, AND category accent-bar pixels.
			const int halfH = h / 2;
			uint32_t topMaxA = 0;
			uint32_t botMaxA = 0;
			int topBrightTextPixels = 0;
			int botBrightTextPixels = 0;
			int topGreenAccentPixels = 0;
			int botRedAccentPixels = 0;
			bool foundTransparentGap = false;
			for (int y = 0; y < h; ++y)
			{
				bool rowAllZero = true;
				for (int x = 0; x < w; ++x)
				{
					const uint32_t px = bgra[static_cast<size_t>(y) * static_cast<size_t>(w) + static_cast<size_t>(x)];
					const uint32_t b = px & 0xFFu;
					const uint32_t g = (px >> 8) & 0xFFu;
					const uint32_t r = (px >> 16) & 0xFFu;
					const uint32_t a = (px >> 24) & 0xFFu;
					Assert::IsTrue(b <= a && g <= a && r <= a, L"premultiplied BGRA invariant violated");
					if (px != 0u)
						rowAllZero = false;
					if (y < halfH - 4)
					{
						if (a > topMaxA) topMaxA = a;
						if (x >= 20 && r >= 150u && g >= 150u && b >= 150u) ++topBrightTextPixels;
						if (x >= 8 && x <= 16 && g > r + 50u && g > b + 20u) ++topGreenAccentPixels;
					}
					if (y > halfH + 4)
					{
						if (a > botMaxA) botMaxA = a;
						if (x >= 20 && r >= 75u && g >= 75u && b >= 75u) ++botBrightTextPixels;
						if (x >= 8 && x <= 16 && r > g + 30u && r > b + 40u) ++botRedAccentPixels;
					}
				}
				if (rowAllZero && y > 4 && y < h - 4)
					foundTransparentGap = true;
			}
			Assert::AreEqual(static_cast<uint32_t>(VpvActivityToast::kCardPeakAlpha), topMaxA);
			Assert::IsTrue(botMaxA >= 111u && botMaxA <= 113u, L"row 1 half-faded alpha must be ~112");
			Assert::IsTrue(foundTransparentGap, L"inter-row gap must stay fully transparent");
			Assert::IsTrue(topBrightTextPixels >= 20, L"row 0 must contain rendered bright foreground text glyphs");
			Assert::IsTrue(botBrightTextPixels >= 20, L"row 1 must contain rendered foreground text glyphs scaled by fade alpha");
			Assert::IsTrue(topGreenAccentPixels >= 10, L"row 0 CadenceRefresh must draw left green accent bar");
			Assert::IsTrue(botRedAccentPixels >= 10, L"row 1 Fallback must draw left red-amber accent bar");

			// BGRA -> RGBA swizzle swaps R & B while preserving G & A.
			Assert::AreEqual(0xE0332211u, Vpv::Diagnostics::ActivityToastGpu::SwizzleBgraToRgba(0xE0112233u));
			std::vector<uint32_t> rgba;
			const uint32_t sample[2] = { 0xFF010203u, 0x80AABBCCu };
			Vpv::Diagnostics::ActivityToastGpu::SwizzleBgraBufferToRgba(sample, 2, rgba);
			Assert::AreEqual(0xFF030201u, rgba[0]);
			Assert::AreEqual(0x80CCBBAAu, rgba[1]);
		}

		TEST_METHOD(RendererDetachRetirementAndMultiControllerTimerSafety)
		{
			// 1. Live provider + async renderer retirement (BLOCKER-1):
			// OnFadeTimerAt must NEVER touch a retired/destroyed renderer once the provider returns nullptr.
			FakeActivityToastIface fakeToast;
			auto liveRenderer = std::make_shared<FakeToastRenderer>();
			liveRenderer->toast = &fakeToast;
			std::shared_ptr<IVideoRenderer> currentSlot = liveRenderer;

			VpvGui::ActivityToastController controller;
			controller.SetRendererProvider([&currentSlot]() { return currentSlot; });

			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Off;
			cfg.corner = VpvActivityToast::Corner::BottomLeft;
			cfg.displaySeconds = 2; // 1500 ms hold + 500 ms fade
			controller.ApplyConfigured(cfg, false, currentSlot, true);

			std::string statusLine, overrideValue;
			bool overrideActive = false;
			controller.CycleHotkey(currentSlot, 1000, statusLine, overrideActive, overrideValue);
			Assert::IsTrue(controller.HasVisibleEntries());
			Assert::IsTrue(controller.IsTimerActive());
			const int setsAfterCycle = fakeToast.setCalls;
			Assert::IsTrue(setsAfterCycle >= 1);

			// Mid-fade timer tick while renderer is alive updates overlay smoothly.
			controller.OnFadeTimerAt(2750);
			Assert::IsTrue(fakeToast.setCalls > setsAfterCycle, L"mid-fade timer tick must push updated alpha");

			// Simulate DestroyVideoRenderer() clearing m_videoRenderer atomically while timer is still running.
			const int setsBeforeRetire = fakeToast.setCalls;
			const int queriesBeforeRetire = liveRenderer->queryCount;
			currentSlot.reset();
			liveRenderer.reset(); // renderer object is now completely destroyed!

			// Firing OnFadeTimerAt after retirement must NOT dereference any freed pointer, must clear state & stop timer.
			controller.OnFadeTimerAt(2800);
			Assert::AreEqual(setsBeforeRetire, fakeToast.setCalls, L"retired renderer must receive zero calls after retirement");
			Assert::IsFalse(controller.IsTimerActive(), L"fade timer must stop immediately when live renderer disappears");
			Assert::IsFalse(controller.HasVisibleEntries(), L"entries must clear when live renderer disappears");
			Assert::IsTrue(queriesBeforeRetire >= 1);

			// 2. Explicit DetachRenderer stops timer and prevents further overlay calls.
			auto liveRenderer2 = std::make_shared<FakeToastRenderer>();
			liveRenderer2->toast = &fakeToast;
			currentSlot = liveRenderer2;
			controller.ApplyConfigured(cfg, false, currentSlot, true);
			controller.CycleHotkey(currentSlot, 5000, statusLine, overrideActive, overrideValue);
			Assert::IsTrue(controller.IsTimerActive());
			const int setsBeforeDetach = fakeToast.setCalls;
			controller.DetachRenderer();
			Assert::IsFalse(controller.IsTimerActive());
			currentSlot.reset();
			controller.OnFadeTimerAt(6750);
			Assert::AreEqual(setsBeforeDetach, fakeToast.setCalls);

			// 3. Multi-controller simultaneous timer safety (map keyed by timerId, no global singleton overwrite).
			FakeActivityToastIface toastA, toastB;
			auto renA = std::make_shared<FakeToastRenderer>();
			auto renB = std::make_shared<FakeToastRenderer>();
			renA->toast = &toastA;
			renB->toast = &toastB;
			std::shared_ptr<IVideoRenderer> slotA = renA;
			std::shared_ptr<IVideoRenderer> slotB = renB;

			VpvGui::ActivityToastController ctrlA;
			VpvGui::ActivityToastController ctrlB;
			ctrlA.SetRendererProvider([&slotA]() { return slotA; });
			ctrlB.SetRendererProvider([&slotB]() { return slotB; });
			ctrlA.ApplyConfigured(cfg, false, slotA, true);
			ctrlB.ApplyConfigured(cfg, false, slotB, true);

			ctrlA.CycleHotkey(slotA, 1000, statusLine, overrideActive, overrideValue);
			ctrlB.CycleHotkey(slotB, 1000, statusLine, overrideActive, overrideValue);
			Assert::IsTrue(ctrlA.IsTimerActive() && ctrlB.IsTimerActive(),
				L"two controllers must hold independent active Win32 timers simultaneously");

			ctrlA.Shutdown();
			Assert::IsFalse(ctrlA.IsTimerActive());
			Assert::IsTrue(ctrlB.IsTimerActive(), L"shutting down ctrlA must not cancel ctrlB's timer");
			const int bClearsBefore = toastB.clearCalls;
			ctrlB.OnFadeTimerAt(3500);
			Assert::IsTrue(toastB.clearCalls > bClearsBefore, L"ctrlB must still expire and clear its overlay independently");
			Assert::IsFalse(ctrlB.IsTimerActive());

			controller.Shutdown();
			ctrlB.Shutdown();
		}

		TEST_METHOD(LivePathwaySwitchAndExtensionFallbackMerge)
		{
			// 1. MergeFallbackHeadings unit contract (HIGH-2):
			// extension fallback MUST override clean "Fallbacks engaged: none" and merge/deduplicate active entries.
			Assert::AreEqual(
				std::string("Fallbacks engaged: dither (libplacebo dither)"),
				VpvActivityToast::MergeFallbackHeadings(
					"Fallbacks engaged: dither (libplacebo dither)",
					"Fallbacks engaged: none"));
			Assert::AreEqual(
				std::string("Fallbacks engaged: global shortcuts (hook); dither (libplacebo dither)"),
				VpvActivityToast::MergeFallbackHeadings(
					"Fallbacks engaged: global shortcuts (hook)",
					"Fallbacks engaged: dither (libplacebo dither)"));
			Assert::AreEqual(
				std::string("Fallbacks engaged: dither (libplacebo dither)"),
				VpvActivityToast::MergeFallbackHeadings(
					"Fallbacks engaged: dither (libplacebo dither)",
					"Fallbacks engaged: dither (libplacebo dither)"));
			Assert::AreEqual(
				std::string("Fallbacks engaged: none"),
				VpvActivityToast::MergeFallbackHeadings(
					"Fallbacks engaged: none",
					"Fallbacks engaged: none"));

			// 2. End-to-end Poll() merging extension fallback over renderer's "Fallbacks engaged: none".
			FakeActivityToastIface fakeToast;
			auto renderer = std::make_shared<FakeToastRenderer>();
			renderer->toast = &fakeToast;

			VpvGui::ActivityToastController controller;
			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Brief;
			cfg.corner = VpvActivityToast::Corner::BottomLeft;
			cfg.displaySeconds = 4;
			controller.ApplyConfigured(cfg, false, renderer, true);

			fakeToast.hasSnapshot = true;
			fakeToast.snapshot = MakeBaselineSnapshot(); // fallbackHeading == "Fallbacks engaged: none"
			controller.Poll(renderer, false, false, "Fallbacks engaged: none", 1000);
			Assert::IsFalse(controller.HasVisibleEntries(), L"baseline with no fallbacks must emit 0 toasts");

			const int setsBeforeFallback = fakeToast.setCalls;
			controller.Poll(renderer, false, false, "Fallbacks engaged: dither (libplacebo dither)", 1200);
			Assert::IsTrue(controller.HasVisibleEntries(),
				L"Poll() must merge extension fallback over renderer 'Fallbacks engaged: none' and emit fallback toast");
			Assert::IsTrue(fakeToast.setCalls > setsBeforeFallback);
			Assert::IsTrue(controller.IsTimerActive());

			// 3. Live VP-V -> Original pathway switch while toasts are actively displayed (MEDIUM-1):
			// MUST immediately clear GPU overlay, stop fade timer, clear entries, and report EffectiveConfig().mode == Off.
			const int clearsBeforeSwitch = fakeToast.clearCalls;
			controller.SetOriginalPathway(true, renderer);
			Assert::IsTrue(fakeToast.clearCalls > clearsBeforeSwitch,
				L"live switch to Original pathway must immediately clear active GPU toast overlay");
			Assert::IsFalse(controller.IsTimerActive(), L"live switch to Original pathway must stop fade timer");
			Assert::IsFalse(controller.HasVisibleEntries(), L"live switch to Original pathway must clear visible entries");
			Assert::IsTrue(controller.EffectiveConfig().mode == VpvActivityToast::Mode::Off,
				L"EffectiveConfig().mode must report Off on Original pathway");

			// 4. Renderer-side GetSnapshot reporting originalPathway == true (with return false) clears active toast in Poll().
			controller.SetOriginalPathway(false, renderer);
			std::string statusLine, overrideValue;
			bool overrideActive = false;
			controller.CycleHotkey(renderer, 2000, statusLine, overrideActive, overrideValue); // Brief -> Detailed (pushes notice)
			Assert::IsTrue(controller.HasVisibleEntries());
			Assert::IsTrue(controller.IsTimerActive());

			fakeToast.hasSnapshot = false;
			fakeToast.reportOriginalPathwayWhenEmpty = true;
			const int clearsBeforeOrigPoll = fakeToast.clearCalls;
			controller.Poll(renderer, false, false, "", 2100);
			Assert::IsTrue(fakeToast.clearCalls > clearsBeforeOrigPoll,
				L"Poll() must clear active GPU overlay when GetSnapshot reports originalPathway == true");
			Assert::IsFalse(controller.IsTimerActive());
			Assert::IsFalse(controller.HasVisibleEntries());

			controller.Shutdown();
		}

		TEST_METHOD(AbiBridgeControllerLifecycleAndOriginalPathwayNegativeControl)
		{
			// 1. ABI stability: kVpvExtensionAbi remains 2 and IVpvActivityToast has exact IID.
			Assert::AreEqual(2u, Vpv::kVpvExtensionAbi);
			Assert::AreEqual(std::string("vpv.activity_toast.v1"), std::string(Vpv::IVpvActivityToast::Iid()));

			// 2. VpvCalls round-trip (plus null/plain renderer negative controls).
			FakeActivityToastIface fakeToast;
			auto renderer = std::make_shared<FakeToastRenderer>();
			renderer->toast = &fakeToast;

			Assert::IsTrue(Vpv::QueryExtension(renderer.get(), Vpv::IVpvActivityToast::Iid()) == static_cast<Vpv::IVpvActivityToast*>(&fakeToast));

			VpvActivityToast::LiveActivitySnapshot queried;
			Assert::IsFalse(VpvCalls::GetActivityToastSnapshot(nullptr, queried));
			Assert::IsFalse(VpvCalls::SetActivityToastOverlay(nullptr, nullptr, 0, 0, 0, 0));

			FakeToastRenderer plainRenderer; // no toast extension -> negative control
			Assert::IsFalse(VpvCalls::GetActivityToastSnapshot(&plainRenderer, queried));
			Assert::IsFalse(VpvCalls::SetActivityToastOverlay(&plainRenderer, nullptr, 0, 0, 0, 0));

			// 3. End-to-end ActivityToastController on VP-V pathway.
			VpvGui::ActivityToastController controller;
			VpvActivityToast::Config cfg;
			cfg.mode = VpvActivityToast::Mode::Off;
			cfg.corner = VpvActivityToast::Corner::BottomRight;
			cfg.displaySeconds = 2;
			controller.ApplyConfigured(cfg, false, renderer, true);
			Assert::IsFalse(controller.IsTimerActive(), L"Off mode must not start fade timer");

			// Hotkey Off -> Brief pushes confirmation notice & uploads BGRA overlay.
			std::string statusLine;
			bool overrideActive = false;
			std::string overrideValue;
			controller.CycleHotkey(renderer, 1000, statusLine, overrideActive, overrideValue);
			Assert::AreEqual(std::string("Activity toast: Brief"), statusLine);
			Assert::IsTrue(overrideActive);
			Assert::AreEqual(std::string("brief"), overrideValue);
			Assert::IsTrue(fakeToast.setCalls >= 1 && fakeToast.lastWidth > 0 && fakeToast.lastHeight > 0);
			Assert::AreEqual(static_cast<int>(VpvActivityToast::Corner::BottomRight), fakeToast.lastCorner);

			// Poll with baseline then genuine refresh transition -> uploads new toast bitmap.
			fakeToast.hasSnapshot = true;
			fakeToast.snapshot = MakeBaselineSnapshot();
			controller.Poll(renderer, false, false, "", 1200);
			fakeToast.snapshot.displayRefreshHz = 60.0;
			controller.Poll(renderer, false, false, "", 1300);
			const int setsBefore = fakeToast.setCalls;
			controller.Poll(renderer, false, false, "", 1400);
			Assert::IsTrue(fakeToast.setCalls > setsBefore, L"debounced refresh change must push updated BGRA stack");

			// After expiry (t=4000 > 1400 + 2000), Poll clears GPU overlay & kills fade timer (zero idle CPU).
			const int clearsBefore = fakeToast.clearCalls;
			controller.Poll(renderer, false, false, "", 4000);
			Assert::IsTrue(fakeToast.clearCalls > clearsBefore, L"expired stack must clear GPU overlay");
			Assert::IsFalse(controller.IsTimerActive(), L"fade timer must stop immediately once stack is empty");

			// 4. ORIGINAL-PATHWAY NEGATIVE CONTROLS (Model + Controller + 5th Overlay Merge).
			{
				// (a) Model::Observe clears active stack & emits zero when originalPathway == true.
				VpvActivityToast::Model origModel(1);
				VpvActivityToast::Config onCfg;
				onCfg.mode = VpvActivityToast::Mode::Detailed;
				origModel.SetConfig(onCfg);
				origModel.PushNotice(VpvActivityToast::Category::System, "Pre-existing", 1000);
				Assert::IsTrue(origModel.HasVisibleEntries());

				auto origSnap = MakeBaselineSnapshot();
				origSnap.originalPathway = true;
				origSnap.displayRefreshHz = 60.0;
				origModel.Observe(origSnap, 1100, &FallbackPlainText::FormatHeadingNotice);
				Assert::IsFalse(origModel.HasVisibleEntries(),
					L"Original-pathway negative control: Model must clear stack and emit 0 entries");
			}
			{
				// (b) ActivityToastController refuses hotkey & uploads 0 overlays on Original pathway.
				controller.ApplyConfigured(cfg, true, renderer, true);
				const int setsOnOriginalBefore = fakeToast.setCalls;
				controller.CycleHotkey(renderer, 5000, statusLine, overrideActive, overrideValue);
				Assert::IsTrue(Contains(statusLine, "Original pathway"));
				Assert::IsFalse(overrideActive);
				Assert::IsFalse(controller.IsTimerActive());
				controller.Poll(renderer, false, false, "Fallbacks engaged: dither (test)", 5100);
				Assert::AreEqual(setsOnOriginalBefore, fakeToast.setCalls,
					L"Original-pathway negative control: zero overlay uploads allowed on Original pathway");
			}
			{
				// (c) 5th-overlay merge: Original pathway leaves base overlays untouched; VP-V appends 5th slot!
				const FakeOverlaySlot base[4] = { { 1 }, { 2 }, { 3 }, { 4 } };
				const FakeOverlaySlot toastSlot{ 99 };
				FakeOverlaySlot merged[5]{};
				const FakeOverlaySlot* outPtr = nullptr;
				int outCount = 0;

				// Negative control: OriginalPathway() == true -> zero overlay attachment!
				Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::AttachFifthOverlay(
					base, 4, toastSlot, merged, outPtr, outCount, true));
				Assert::IsTrue(outPtr == base, L"Original pathway must keep base overlay pointer untouched");
				Assert::AreEqual(4, outCount, L"Original pathway must keep base overlay count untouched");

				// Paired positive control: OriginalPathway() == false -> attaches 5th overlay preserving all 4 base slots!
				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::AttachFifthOverlay(
					base, 4, toastSlot, merged, outPtr, outCount, false));
				Assert::IsTrue(outPtr == merged);
				Assert::AreEqual(5, outCount);
				Assert::AreEqual(1, merged[0].tag);
				Assert::AreEqual(4, merged[3].tag);
				Assert::AreEqual(99, merged[4].tag);
			}
			{
				// (d) LifecycleRegistry + ActivityToastLifecycleModule destroys ONLY the released host's GPU state.
				// TD-28: Declare hosts/counters first, then RAII ScopedLifecycleHost guards so throws never leave dangling lambdas.
				int hostAReleased = 0;
				int hostBReleased = 0;
				int dummyHostA = 0;
				int dummyHostB = 0;
				struct ScopedLifecycleHost
				{
					const void* host;
					~ScopedLifecycleHost()
					{
						Vpv::Diagnostics::ActivityToastGpu::LifecycleRegistry::Instance().Register(host, nullptr);
					}
				};
				ScopedLifecycleHost guardA{ &dummyHostA };
				ScopedLifecycleHost guardB{ &dummyHostB };
				auto& reg = Vpv::Diagnostics::ActivityToastGpu::LifecycleRegistry::Instance();
				reg.Register(&dummyHostA, [&hostAReleased] { ++hostAReleased; });
				reg.Register(&dummyHostB, [&hostBReleased] { ++hostBReleased; });

				Vpv::Diagnostics::ActivityToastGpu::ActivityToastLifecycleModule mod;
				RendererExtension::LifecycleFacts facts{};
				facts.kind = RendererExtension::Lifecycle::GpuReleased;
				facts.host = &dummyHostA;
				mod.OnLifecycle(facts);
				Assert::AreEqual(1, hostAReleased, L"GpuReleased must invoke cleanup for released host");
				Assert::AreEqual(0, hostBReleased, L"GpuReleased must not touch other hosts");

				// Second GpuReleased on same host is a no-op (already unregistered).
				mod.OnLifecycle(facts);
				Assert::AreEqual(1, hostAReleased);

				// Shutdown cleans up host B.
				facts.kind = RendererExtension::Lifecycle::Shutdown;
				facts.host = &dummyHostB;
				mod.OnLifecycle(facts);
				Assert::AreEqual(1, hostBReleased);

				// TD-28 negative control: 3-arg Register separates GpuReleased (releaseFn) vs Shutdown(host==nullptr) (forgetOnShutdownFn).
				{
					int releaseCalls = 0;
					int forgetCalls = 0;
					reg.Register(&dummyHostA,
						[&releaseCalls] { ++releaseCalls; },
						[&forgetCalls] { ++forgetCalls; });
					RendererExtension::LifecycleFacts gpuRel{};
					gpuRel.kind = RendererExtension::Lifecycle::GpuReleased;
					gpuRel.host = &dummyHostA;
					mod.OnLifecycle(gpuRel);
					Assert::AreEqual(1, releaseCalls, L"TD-28: GpuReleased must invoke releaseFn");
					Assert::AreEqual(0, forgetCalls, L"TD-28: GpuReleased must not invoke forgetOnShutdownFn");

					releaseCalls = 0;
					forgetCalls = 0;
					reg.Register(&dummyHostA,
						[&releaseCalls] { ++releaseCalls; },
						[&forgetCalls] { ++forgetCalls; });
					RendererExtension::LifecycleFacts shutAll{};
					shutAll.kind = RendererExtension::Lifecycle::Shutdown;
					shutAll.host = nullptr;
					mod.OnLifecycle(shutAll);
					Assert::AreEqual(0, releaseCalls, L"TD-28: Shutdown(host==nullptr) must not invoke releaseFn");
					Assert::AreEqual(1, forgetCalls, L"TD-28: Shutdown(host==nullptr) must invoke forgetOnShutdownFn");
				}
			}

			controller.Shutdown();
		}
	};

	TEST_CLASS(ActivityToastAbaAndRelatchCpuTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap06HostInstanceIdAbaRebuildRelatchAndLifecycleShutdown)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap06HostInstanceIdAbaRebuildRelatchAndLifecycleShutdown)
		{
			struct PathwayResetGuard
			{
				PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
				~PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			} pathwayGuard;

			struct AbaHostRenderer final : IVideoRenderer, Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId
			{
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
				double EntryLatencyMs() const override { return 0.0; }
				double ExitLatencyMs() const override { return 0.0; }
				uint64_t DroppedFrameCount() const override { return 0; }
				Vpv::IVpvActivityToast* toast = nullptr;
				uint64_t instanceId = 1;
				Vpv::ScopedExtensionProvider hostIdProvider{ this, [this](const char* iid) -> void* {
					if (toast && iid && std::strcmp(iid, Vpv::IVpvActivityToast::Iid()) == 0)
						return toast;
					if (iid && std::strcmp(iid, Vpv::Diagnostics::ActivityToastGpu::kHostInstanceIdIid) == 0)
						return static_cast<Vpv::Diagnostics::ActivityToastGpu::IHostInstanceId*>(this);
					return nullptr;
				} };
				uint64_t GetHostInstanceId() const override { return instanceId; }
			};

			FakeActivityToastIface fakeToast;
			fakeToast.hasSnapshot = true;
			fakeToast.snapshot = MakeBaselineSnapshot();

			VpvGui::ActivityToastController controller;
			struct ControllerGuard { VpvGui::ActivityToastController& c; ~ControllerGuard() { c.Shutdown(); } } ctrlGuard{ controller };

			alignas(AbaHostRenderer) unsigned char storage[sizeof(AbaHostRenderer)]{};
			AbaHostRenderer* rawHost = new (storage) AbaHostRenderer();
			struct PlacementGuard
			{
				AbaHostRenderer** ptr;
				~PlacementGuard()
				{
					if (ptr && *ptr)
					{
						(*ptr)->~AbaHostRenderer();
						*ptr = nullptr;
					}
				}
			} placementGuard{ &rawHost };
			rawHost->toast = &fakeToast;
			rawHost->instanceId = 1;

			auto makeAlias = [](AbaHostRenderer* p) {
				return std::shared_ptr<IVideoRenderer>(static_cast<IVideoRenderer*>(p), [](IVideoRenderer*) {});
			};
			const void* const addr1 = rawHost;
			std::shared_ptr<IVideoRenderer> renderer = makeAlias(rawHost);

			TempCfgFile cfgFile("[vpv]\nactivity_toast: brief\nactivity_toast_corner: bottom-right\nactivity_toast_seconds: 5\n");
			ConfigFile cfg;
			Assert::IsTrue(cfg.Load(cfgFile.path, ConfigFile::ReadPolicy::Fresh));
			VpvActivityToast::Config toastCfg;
			std::string cfgErr;
			Assert::IsTrue(VpvGui::ReadActivityToastConfig(cfg, toastCfg, cfgErr), ToWide(cfgErr).c_str());
			Assert::IsTrue(toastCfg.mode == VpvActivityToast::Mode::Brief);
			Assert::IsTrue(toastCfg.corner == VpvActivityToast::Corner::BottomRight);
			Assert::AreEqual(5, toastCfg.displaySeconds);
			controller.ApplyConfigured(toastCfg, false, renderer, false);

			std::string statusLine;
			bool overrideActive = false;
			std::string overrideValue;
			controller.CycleHotkey(renderer, 1000, statusLine, overrideActive, overrideValue);
			controller.Poll(renderer, false, false, "", 1050);
			const int pushCountAfterFirst = fakeToast.setCalls;
			Assert::IsTrue(pushCountAfterFirst >= 1, L"GAP-06: initial host on VP-V pathway must upload toast overlay");

			// Negative control: polling with identical pointer AND unchanged hostInstanceId == 1 does NOT re-upload.
			controller.Poll(renderer, false, false, "", 1100);
			Assert::AreEqual(pushCountAfterFirst, fakeToast.setCalls,
				L"GAP-06 negative control: unchanged hostInstanceId == 1 must not trigger redundant re-upload");

			// Destroy and placement-new a fresh host at the IDENTICAL pointer address with hostInstanceId == 2.
			rawHost->~AbaHostRenderer();
			rawHost = nullptr;
			rawHost = new (storage) AbaHostRenderer();
			Assert::IsTrue(static_cast<const void*>(rawHost) == addr1,
				L"GAP-06: placement-new must reuse the identical host pointer address");
			rawHost->toast = &fakeToast;
			rawHost->instanceId = 2;
			renderer = makeAlias(rawHost);

			controller.Poll(renderer, false, false, "", 1150);
			Assert::AreEqual(pushCountAfterFirst + 1, fakeToast.setCalls,
				L"GAP-06: hostInstanceId 1 -> 2 at identical pointer address must force toast re-upload");

			// Real ActivityToastGpu::NoteDvRelatch Original-pathway suppression vs VP-V increment & ForgetHostOnDestroy.
			int relatchHost = 0;
			struct HostForgetGuard
			{
				const void* h;
				~HostForgetGuard() { Vpv::Diagnostics::ActivityToastGpu::ForgetHostOnDestroy(h); }
			} relatchGuard{ &relatchHost };

			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kOriginal);
			Vpv::Diagnostics::ActivityToastGpu::NoteDvRelatch(&relatchHost);

			Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv);
			pl_frame baseFrame{};
			baseFrame.crop = { 0.0f, 0.0f, 1920.0f, 1080.0f };
			pl_frame srcFrame = baseFrame;
			pl_frame dstFrame = baseFrame;
			Vpv::Diagnostics::ActivityToastGpu::FrameInput fin{};
			fin.host = &relatchHost;
			fin.baseTarget = &baseFrame;
			fin.renderImage = &srcFrame;
			fin.target = &dstFrame;
			fin.sourceSequence = 1;
			fin.sourceWidth = 1920;
			fin.sourceHeight = 1080;
			(void)Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&relatchHost, false, fin);

			VpvActivityToast::LiveActivitySnapshot snap{};
			Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&relatchHost, snap));
			Assert::AreEqual<uint64_t>(0u, snap.dvRelatchCount,
				L"GAP-06 negative control: NoteDvRelatch on Original pathway must be suppressed");

			Vpv::Diagnostics::ActivityToastGpu::NoteDvRelatch(&relatchHost);
			fin.sourceSequence = 2;
			(void)Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&relatchHost, false, fin);
			Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&relatchHost, snap));
			Assert::AreEqual<uint64_t>(1u, snap.dvRelatchCount,
				L"GAP-06: NoteDvRelatch on VP-V pathway must increment dvRelatchCount");

			Vpv::Diagnostics::ActivityToastGpu::ForgetHostOnDestroy(&relatchHost);
			Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&relatchHost, snap),
				L"GAP-06: ForgetHostOnDestroy must erase host state cleanly");
		}
	};

	TEST_CLASS(ActivityToastGpuWarpTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(Gap06WarpToastOverlayBlendRetryAndShutdownForget)
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuWarp")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Gap06WarpToastOverlayBlendRetryAndShutdownForget)
		{
			struct PathwayResetGuard
			{
				PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kVpv); }
				~PathwayResetGuard() { Vpv::RunningPathway::SetForTesting(Vpv::RunningPathway::kUnknown); }
			} pathwayGuard;

			struct ScopedPlTex
			{
				pl_gpu gpu = nullptr;
				pl_tex tex = nullptr;
				~ScopedPlTex()
				{
					if (gpu && tex)
						pl_tex_destroy(gpu, &tex);
				}
			};

			int liveHost = 0;
			int origHost = 0;
			struct HostCleanup
			{
				const void* a;
				const void* b;
				~HostCleanup()
				{
					Vpv::Diagnostics::ActivityToastGpu::ForgetHostOnDestroy(a);
					Vpv::Diagnostics::ActivityToastGpu::ForgetHostOnDestroy(b);
				}
			} hostCleanup{ &liveHost, &origHost };

			{
				TargetLutGpuFixture fixture;
				Assert::IsTrue(fixture.Create(), L"GAP-06: Could not create WARP libplacebo device");
				pl_gpu gpu = fixture.Gpu();
				pl_renderer renderer = fixture.Renderer();
				Assert::IsNotNull(gpu);
				Assert::IsNotNull(renderer);

				const pl_fmt rgba8 = pl_find_named_fmt(gpu, "rgba8");
				Assert::IsNotNull(rgba8, L"GAP-06: rgba8 format must exist on WARP");

				constexpr int kW = 128, kH = 128;
				constexpr int kToastW = 32, kToastH = 32;

				ScopedPlTex srcTex{ gpu, nullptr };
				ScopedPlTex dstTex{ gpu, nullptr };
				{
					pl_tex_params tp{};
					tp.w = kW;
					tp.h = kH;
					tp.format = rgba8;
					tp.sampleable = true;
					tp.host_writable = true;
					srcTex.tex = pl_tex_create(gpu, &tp);
					Assert::IsNotNull(srcTex.tex);
				}
				{
					pl_tex_params tp{};
					tp.w = kW;
					tp.h = kH;
					tp.format = rgba8;
					tp.renderable = true;
					tp.host_readable = true;
					dstTex.tex = pl_tex_create(gpu, &tp);
					Assert::IsNotNull(dstTex.tex);
				}

				const std::vector<uint32_t> darkSrc(size_t(kW) * kH, 0xFF101010u);
				pl_tex_transfer_params upSrc{};
				upSrc.tex = srcTex.tex;
				upSrc.ptr = const_cast<uint32_t*>(darkSrc.data());
				Assert::IsTrue(pl_tex_upload(gpu, &upSrc));

				const std::vector<uint32_t> bgraToast(size_t(kToastW) * kToastH, 0xE0F0F0F0u);
				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::SetOverlay(
					&liveHost, bgraToast.data(), kToastW, kToastH, kToastW * 4,
					static_cast<int>(VpvActivityToast::Corner::BottomRight)),
					L"GAP-06: ActivityToastGpu::SetOverlay must accept BGRA toast bitmap");
				Vpv::Diagnostics::ActivityToastGpu::NoteDvRelatch(&liveHost);

				pl_frame srcFrame{};
				srcFrame.num_planes = 1;
				srcFrame.planes[0].texture = srcTex.tex;
				srcFrame.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) srcFrame.planes[0].component_mapping[c] = c;
				srcFrame.crop = { 0.0f, 0.0f, float(kW), float(kH) };
				srcFrame.repr = pl_color_repr_rgb;
				srcFrame.color = pl_color_space_srgb;

				pl_frame baseTarget{};
				baseTarget.num_planes = 1;
				baseTarget.planes[0].texture = dstTex.tex;
				baseTarget.planes[0].components = 4;
				for (int c = 0; c < 4; ++c) baseTarget.planes[0].component_mapping[c] = c;
				baseTarget.crop = { 0.0f, 0.0f, float(kW), float(kH) };
				baseTarget.repr = pl_color_repr_rgb;
				baseTarget.color = pl_color_space_srgb;

				pl_frame target = baseTarget;
				Vpv::Diagnostics::ActivityToastGpu::FrameInput fin{};
				fin.host = &liveHost;
				fin.gpu = gpu;
				fin.baseTarget = &baseTarget;
				fin.renderImage = &srcFrame;
				fin.target = &target;
				fin.sourceSequence = 10;
				fin.sourceWidth = kW;
				fin.sourceHeight = kH;
				fin.scrR = float(kW);
				fin.scrB = float(kH);
				fin.screenHeight = float(kH);

				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&liveHost, false, fin),
					L"GAP-06: UpdateFrameAndOverlay must upload WARP pl_tex and attach 5th pl_overlay");
				Assert::AreEqual(1, target.num_overlays);
				Assert::IsNotNull(target.overlays);
				Assert::AreEqual(1, target.overlays[0].num_parts);
				const pl_rect2df placed = target.overlays[0].parts[0].dst;
				Assert::IsTrue(placed.x0 >= float(kW / 2) && placed.y0 >= float(kH / 2),
					L"GAP-06: bottom-right toast placement must sit in the bottom-right quadrant");

				Assert::IsTrue(pl_render_image(renderer, &srcFrame, &target, &pl_render_default_params),
					L"GAP-06: pl_render_image with attached ActivityToastGpu overlay must succeed on WARP");
				std::vector<uint32_t> blended(size_t(kW) * kH, 0u);
				pl_tex_transfer_params dl{};
				dl.tex = dstTex.tex;
				dl.ptr = blended.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));

				const int cx = (std::max)(0, (std::min)(kW - 1, static_cast<int>((placed.x0 + placed.x1) * 0.5f)));
				const int cy = (std::max)(0, (std::min)(kH - 1, static_cast<int>((placed.y0 + placed.y1) * 0.5f)));
				const size_t toastCenterIdx = size_t(cy) * kW + size_t(cx);
				const size_t interiorIdx = size_t(4) * kW + size_t(4);
				const uint32_t blendedToastR = blended[toastCenterIdx] & 0xFFu;
				const uint32_t blendedInteriorR = blended[interiorIdx] & 0xFFu;
				Assert::IsTrue(blendedToastR > blendedInteriorR + 100u,
					L"GAP-06: WARP toast overlay must alpha-blend bright pixels into placed bottom-right rect");

				VpvActivityToast::LiveActivitySnapshot snap{};
				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&liveHost, snap));
				Assert::AreEqual<uint64_t>(1u, snap.dvRelatchCount);

				// ReattachOnRetry: stripped overlays + updated crop recomputes placement and reattaches on VP-V,
				// whereas originalPathway == true refuses reattachment.
				pl_frame stripped = baseTarget;
				stripped.crop = { 0.0f, 8.0f, float(kW), float(kH - 16) };
				pl_frame retryOrigOut{};
				Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::ReattachOnRetry(&liveHost, true, stripped, retryOrigOut),
					L"GAP-06 negative control: ReattachOnRetry must return false on Original pathway");
				Assert::AreEqual(0, retryOrigOut.num_overlays);

				pl_frame retryVpvOut{};
				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::ReattachOnRetry(&liveHost, false, stripped, retryVpvOut),
					L"GAP-06: ReattachOnRetry must reattach toast overlay and recompute placement on retry");
				Assert::AreEqual(1, retryVpvOut.num_overlays);
				Assert::IsNotNull(retryVpvOut.overlays);
				Assert::IsTrue(retryVpvOut.overlays[0].parts[0].dst.y1 < placed.y1,
					L"GAP-06: ReattachOnRetry must shift bottom placement upward for letterboxed retry crop");

				// Negative control: originalPathway == true in UpdateFrameAndOverlay suppresses overlay & clears pending state.
				Assert::IsTrue(Vpv::Diagnostics::ActivityToastGpu::SetOverlay(
					&origHost, bgraToast.data(), kToastW, kToastH, kToastW * 4,
					static_cast<int>(VpvActivityToast::Corner::BottomRight)));
				pl_frame targetOrig = baseTarget;
				Vpv::Diagnostics::ActivityToastGpu::FrameInput finOrig = fin;
				finOrig.host = &origHost;
				finOrig.target = &targetOrig;
				Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::UpdateFrameAndOverlay(&origHost, true, finOrig),
					L"GAP-06 negative control: originalPathway == true must suppress toast upload/overlay");
				Assert::AreEqual(0, targetOrig.num_overlays);
				Assert::IsTrue(pl_render_image(renderer, &srcFrame, &targetOrig, &pl_render_default_params));
				std::vector<uint32_t> passthrough(size_t(kW) * kH, 0u);
				dl.ptr = passthrough.data();
				Assert::IsTrue(pl_tex_download(gpu, &dl));
				Assert::IsTrue((passthrough[toastCenterIdx] & 0xFFu) < blendedInteriorR + 16u,
					L"GAP-06 negative control: Original pathway must leave corner unblended");
				VpvActivityToast::LiveActivitySnapshot origSnap{};
				Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&origHost, origSnap));
				Assert::IsTrue(origSnap.originalPathway);
			}

			// fixture (pl_d3d11 + pl_renderer) is now destroyed while liveHost still had its uploaded toast state registered
			// in LifecycleRegistry. Shutdown(host=nullptr) must invoke ForgetHostOnDestroy without touching the freed pl_gpu.
			Vpv::Diagnostics::ActivityToastGpu::ActivityToastLifecycleModule mod;
			RendererExtension::LifecycleFacts facts{};
			facts.kind = RendererExtension::Lifecycle::Shutdown;
			facts.host = nullptr;
			mod.OnLifecycle(facts);

			VpvActivityToast::LiveActivitySnapshot afterShutdown{};
			Assert::IsFalse(Vpv::Diagnostics::ActivityToastGpu::GetSnapshot(&liveHost, afterShutdown),
				L"GAP-06: Lifecycle::Shutdown(nullptr) after pl_d3d11_destroy must forget liveHost cleanly");
		}
	};
}
