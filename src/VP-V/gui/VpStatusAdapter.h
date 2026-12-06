// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V GUI adapter (WP-11): the ONE place the dialog and the stats overlay get VP's status
// lines and dispatch VP's shortcuts. VideoProcessorDlg.cpp (Bill's file) keeps one call per
// site; the wording and order live in src/VP-V/core/StatusText.h (CPU-tested), the renderer's VP
// lines arrive through the vpv.modules.v1 extension interface (Status, module "vp"; src/VP-V/abi).
//
// W1-C14: this file is a THIN CLIENT of the one status reader,
// src/VP-V/modules/control/diagnostics/StatusExtension.h. It only polls the renderer and the
// dialog's getters and converts CString <-> std::wstring; reading and composing the lines
// (fallbacks heading, Ctrl+I rows, crash-state keys, bundle lines) happens in the extension.
//
// Windows/MFC side (CString, IVideoRenderer); header-only so it needs no project registration
// beyond the includer. Every function reproduces the old dialog code's text byte for byte
// (src/VP-V/tests/VpStatusAdapterTests.cpp compares it with verbatim copies of that code).

#include <IRenderer.h>
#include <VP-V/core/lib/IntentInterpreterSupport.h>
#include <VP-V/modules/control/diagnostics/RawCaptureRecorder.h>
#include <VP-V/modules/control/diagnostics/StatusExtension.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/core/FallbackCatalog.h>
#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/StatusText.h>
#include <VP-V/gui/VpShortcuts.h>
#include <VP-V/gui/ShortcutObserverStatus.h>
#include <VP-V/gui/HostFallbacks.h>
#include <VP-V/gui/VpvLiveReloadStatus.h>

#include <VP-V/core/lib/GeneralRateAssumed.h>
#include <algorithm>
#include <atlstr.h>
#include <functional>
#include <string>
#include <utility>
#include <vector>

namespace VpvGui
{
	using WLine = VpStatusText::Line<wchar_t>;

	inline std::wstring Wide(const CString& text) { return std::wstring(text.GetString(), static_cast<size_t>(text.GetLength())); }
	// As the old call sites converted a status line: CStringA (the ANSI code page).
	inline std::string Narrow(const std::wstring& text) { return std::string(CStringA(text.c_str()).GetString()); }

	// One poll of the renderer's VP module: what the old GetDejudderStatus / GetFallbacksStatus /
	// GetLedDriveStatus / GetSourceResolutionStatus calls returned (StatusExtension::Snapshot).
	using Snapshot = StatusExtension::Snapshot;

	// S-3f b: a host-owned Fallbacks entry (`note`, "" = none; ShortcutObserverStatus.h) added to a
	// poll's Fallbacks line, so every reader of the snapshot (Config status + one-time notice, Ctrl+I,
	// crash state, Ctrl+Alt+D bundle) shows it. Without a note the snapshot is unchanged.
	inline Snapshot WithHostFallbacks(Snapshot snapshot, const std::string& note)
	{
		const std::vector<FallbackStatus::Entry> held = HostFallbacks::Registry().Entries();   // HI-1: the GUI's own entries
		if (note.empty() && held.empty())
			return snapshot;
		std::string heading = snapshot.vp.fallbacks.known ? Narrow(snapshot.vp.fallbacks.text) : std::string();
		heading = ShortcutObserverStatus::WithEntry(heading, note);
		for (const FallbackStatus::Entry& entry : held)
			heading = FallbackStatus::AppendEntry(heading, entry);
		snapshot.vp.fallbacks.Set(true, Wide(CString(heading.c_str())));
		return snapshot;
	}

	// P6-RATE (CB-A-3): the executable's own unmeasured-rate fallbacks (the DV tunnel formatter's packet-loss
	// limits are compiled into this image; the renderer reports its own through its Fallbacks line) as a
	// "rate assumed" entry of the Fallbacks line. Unchanged while no site here assumes a rate.
	inline Snapshot WithHostRateAssumed(Snapshot snapshot)
	{
		const FallbackCatalog::Decision decision = FallbackCatalog::RateAssumed(GeneralRate::AssumedRatesSnapshot());
		if (!decision.engaged)
			return snapshot;
		const std::string heading = snapshot.vp.fallbacks.known ? Narrow(snapshot.vp.fallbacks.text) : std::string();
		// The renderer may already report its own "rate assumed"; the executable's entry then keeps a distinct id.
		const std::vector<std::string> ids = FallbackStatus::Ids(heading);
		const bool rendererReports = std::find(ids.begin(), ids.end(), decision.id) != ids.end();
		const std::string id = rendererReports ? decision.id + " in the player" : decision.id;
		snapshot.vp.fallbacks.Set(true, Wide(CString(FallbackStatus::AppendEntry(heading, { id, decision.reason }).c_str())));
		return snapshot;
	}

	inline Snapshot WithLiveReloadFallback(Snapshot snapshot)
	{
		const std::vector<FallbackStatus::Entry> held = HostFallbacks::Registry().Entries();
		std::string heading = snapshot.vp.fallbacks.known ? Narrow(snapshot.vp.fallbacks.text) : std::string();
		bool added = false;
		for (const FallbackStatus::Entry& entry : held)
		{
			if (entry.id == Vpv::Gui::LiveReloadStatus::kId)
			{
				heading = FallbackStatus::AppendEntry(heading, entry);
				added = true;
			}
		}
		if (added)
			snapshot.vp.fallbacks.Set(true, Wide(CString(heading.c_str())));
		return snapshot;
	}

	inline Snapshot Poll(IVideoRenderer* renderer)
	{
		CString text;
		const bool answered = renderer && VpvCalls::GetModuleStatus(renderer, VpStatusText::kRendererModule, text);
		Snapshot snapshot = StatusExtension::Read(renderer != nullptr, answered, answered ? Wide(text) : std::wstring());
		if (Vpv::RunningPathway::Original())
			return WithLiveReloadFallback(std::move(snapshot));
		return WithHostRateAssumed(WithHostFallbacks(
			std::move(snapshot),
			ShortcutObserverStatus::CurrentNote()));
	}

	// The "Fallbacks engaged" heading for the one-time notices and the Config status ("" = none).
	inline std::string FallbacksHeading(const Snapshot& snapshot)
	{
		return StatusExtension::FallbacksHeading(snapshot, Narrow);
	}

	// The dialog's own VP lines (its state, not the renderer's).
	struct DialogLines
	{
		CString keyOverrides;   // KeyOverrideSummary()
		CString room;           // AmbientOverlayLine()
		CString content;        // ContentIntentLine()
		IntentStatus intent;    // m_intentStatus
	};

	// The dialog's wide texts for the extension (intent lines from the interpreter, as before).
	inline StatusExtension::DialogTexts DialogTextsOf(const DialogLines& dialog)
	{
		StatusExtension::DialogTexts texts;
		texts.motionIntent = Wide(CString(IntentInterpreter::MotionIntentLine(dialog.intent.motion).c_str()));
		texts.blackIntent = Wide(CString(IntentInterpreter::BlackIntentLine(dialog.intent.black).c_str()));
		texts.displayIntent = Wide(CString(IntentInterpreter::DisplayIntentLine(dialog.intent.display).c_str()));
		texts.keyOverrides = Wide(dialog.keyOverrides);
		texts.room = Wide(dialog.room);
		texts.content = Wide(dialog.content);
		return texts;
	}

	// Ctrl+I: VP's rows for the overlay's two extension points. RowVec is the overlay's row vector
	// (value_type constructible from {CString label, CString value}). The de-judder line is the
	// VP Renderer's only, as before.
	template <class RowVec>
	void FillCtrlIRows(RowVec& afterShaderRule, RowVec& afterShaders, const Snapshot& snapshot,
		const DialogLines& dialog, bool isAlphaRenderer)
	{
		const VpStatusText::CtrlIRows<wchar_t> rows =
			StatusExtension::CtrlIRows(snapshot, DialogTextsOf(dialog), isAlphaRenderer);
		afterShaderRule.clear();
		afterShaders.clear();
		for (const auto& row : rows.afterShaderRule)
			afterShaderRule.push_back({ CString(row.label.c_str()), CString(row.value.c_str()) });
		for (const auto& row : rows.afterShaders)
			afterShaders.push_back({ CString(row.label.c_str()), CString(row.value.c_str()) });
	}

	// Crash state: the renderer-owned keys. Recorder has SetValue(std::string, std::string).
	// presentation and render stall are the host's own getters (Bill's), read here as before.
	// `content` is ContentIntentLine(), `intent` m_intentStatus (unused without a renderer).
	template <class Recorder>
	void RecordCrashState(Recorder& recorder, IVideoRenderer* renderer, const Snapshot& snapshot,
		const CString& content, const IntentStatus& intent)
	{
		StatusExtension::HostLines host;
		StatusExtension::DialogTexts texts;
		if (renderer)
		{
			CString text;
			const bool presentation = renderer->GetPresentationTimingStatus(text);
			host.presentation.Set(presentation, Wide(text));
			const bool stall = renderer->GetRenderStallStatus(text);
			host.renderStall.Set(stall, Wide(text));
			DialogLines dialog;
			dialog.intent = intent;
			texts = DialogTextsOf(dialog);
			texts.content = Wide(content);
		}
		for (const auto& line : StatusExtension::CrashState(snapshot, host, texts, Narrow))
			recorder.SetValue(line.first, line.second);
	}

	// Ctrl+Alt+D: the renderer's live lines at the key press, appended in the old order.
	template <class Settings>
	void AppendBundleSettings(Settings& settings, IVideoRenderer* renderer)
	{
		if (!renderer)
			return;
		const Snapshot snapshot = Poll(renderer);
		StatusExtension::HostLines host;
		CString text;
		const bool presentation = renderer->GetPresentationTimingStatus(text);
		host.presentation.Set(presentation, Wide(text));
		const bool stall = renderer->GetRenderStallStatus(text);
		host.renderStall.Set(stall, Wide(text));
		const bool output = renderer->GetOutputModeInfo(text);
		host.outputMode.Set(output, Wide(text));
		for (const auto& item : StatusExtension::Bundle(snapshot, host, Narrow))
			settings.emplace_back(item.first, item.second);
	}

	// "sports (inferred)" / "film (from metadata)" / "classifying (...)"; empty while off.
	inline CString ContentIntentLine(const ContentIntentStatus& status)
	{
		VpStatusText::ContentFacts facts;
		facts.enabled = status.enabled;
		facts.classified = status.content != ContentClass::Unknown;
		facts.reason = status.reason;
		facts.content = ToString(status.content);
		facts.source = DisplayName(status.source);
		facts.sceneRecordPairs = status.sceneRecordPairs;
		facts.privateCutPairs = status.privateCutPairs;
		if (status.candidate != ContentClass::Unknown && status.candidate != status.content)
			facts.pendingCandidate = ToString(status.candidate);
		CString line;
		const std::string text = VpStatusText::ContentLine(facts);
		if (!text.empty())
			line.Format(TEXT("%hs"), text.c_str());   // the old line was built with %hs
		return line;
	}

	inline CString AmbientLine(const VpStatusText::AmbientFacts& facts)
	{
		return CString(VpStatusText::AmbientLine(facts, [](double lux)
		{
			CString reading;
			reading.Format(TEXT(" (sensor %.1f lux)"), lux);   // as the old line (see DefaultLuxReading)
			return std::string(CStringA(reading).GetString());
		}).c_str());
	}

	// Delta 6 "Key override" items, joined.
	inline CString KeyOverrideSummary(const std::vector<CString>& items)
	{
		std::vector<std::wstring> wide;
		for (const CString& item : items)
			wide.push_back(Wide(item));
		return CString(VpStatusText::KeyOverrideSummary(wide).c_str());
	}

	// ---- VP shortcuts -----------------------------------------------------------------------------
	// What the dialog lends the dispatcher. Handlers whose state still lives in the dialog
	// (room lights: the ambient glue; state report: the diagnostics glue) are callbacks until
	// their own work packages move them (WP-16, WP-17).
	struct CommandHost
	{
		std::function<void()> roomLights;
		std::function<void()> stateReport;
		std::function<void(const CString&)> showDetail;   // the status line (OnRendererDetailString)
		IVideoRenderer* renderer = nullptr;
	};

	// True when the command is VP's (handled or not).
	inline bool DispatchCommand(unsigned int command, const CommandHost& host)
	{
		if (!VpvShortcuts::IsVpCommand(command))
			return false;
		switch (command)
		{
		case ID_COMMAND_ROOM_LIGHTS:
			if (host.roomLights)
				host.roomLights();
			break;
		case ID_COMMAND_STATE_REPORT:
			if (host.stateReport)
				host.stateReport();
			break;
		case ID_COMMAND_RAW_CAPTURE_TOGGLE:
		{
			// Raw capture recording on / off (RawCaptureRecorder.h): the status line is logged
			// by the recorder and shown like the rendered-output capture status.
			const std::string status = RawCaptureRecorder::Instance().Toggle();
			if (host.showDetail)
				host.showDetail(CString(status.c_str()));
			break;
		}
		default:
			break;
		}
		return true;
	}
}
