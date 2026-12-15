// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include "pch.h"

#include "StatusExtension.h"

namespace StatusExtension
{
	Snapshot Read(bool rendererPresent, bool answered, const std::wstring& moduleText)
	{
		Snapshot snapshot;
		snapshot.rendererPresent = rendererPresent;
		if (rendererPresent && answered)
			snapshot.vp = VpStatusText::ReadRendererModule(moduleText);
		return snapshot;
	}

	std::string FallbacksHeading(const Snapshot& snapshot, NarrowFn narrow)
	{
		return snapshot.vp.fallbacks.known ? narrow(snapshot.vp.fallbacks.text) : std::string();
	}

	Rows CtrlIRows(const Snapshot& snapshot, const DialogTexts& dialog, bool isAlphaRenderer)
	{
		VpStatusText::CtrlILines<wchar_t> lines;
		lines.motionIntent = dialog.motionIntent;
		lines.blackIntent = dialog.blackIntent;
		lines.displayIntent = dialog.displayIntent;
		lines.keyOverrides = dialog.keyOverrides;
		lines.room = dialog.room;
		lines.content = dialog.content;
		if (isAlphaRenderer)
			lines.dejudder = snapshot.vp.dejudder.text;
		lines.resync = snapshot.vp.resync.text;
		lines.appearance = snapshot.vp.appearance.text;   // CF-1 FIX1 SHOULD 5
		lines.sceneCuts = snapshot.vp.sceneCuts.text;     // P6-CUTLAW: scene cuts follow U7
		lines.btbWtw = snapshot.vp.btbWtw.text;           // A2: BTB/WTW with its cost (OD 11-11 15:09)
		lines.temporalDetail = snapshot.vp.temporalDetail.text;   // FP4: empty (no row) while temporal detail is off
		lines.fastObjects = snapshot.vp.fastObjects.text;         // Wave B: empty (no row) while fast_objects is off
		lines.lowLatency = snapshot.vp.lowLatency.text;           // Wave B (T-A3): empty while Standard/AvrSafe/Original
		lines.grainSeparation = snapshot.vp.grainSeparation.text; // Wave B (T-A4): empty while off/Original
		lines.outputDepth = snapshot.vp.outputDepth.text;         // Wave B (T-A5): empty on Original
		lines.hdr10Plus = snapshot.vp.hdr10Plus.text;             // Wave B (T-A6): empty while off/Original
		lines.camera = snapshot.vp.camera.text;
		lines.skeleton = snapshot.vp.skeleton.text;
		lines.fallbacks = snapshot.vp.fallbacks.text;
		return VpStatusText::BuildCtrlIRows(lines);
	}

	Pairs CrashState(const Snapshot& snapshot, const HostLines& host, const DialogTexts& dialog, NarrowFn narrow)
	{
		VpStatusText::CrashStateInputs<wchar_t> in;
		if (snapshot.rendererPresent)
		{
			in.dejudder = snapshot.vp.dejudder;
			in.fallbacks = snapshot.vp.fallbacks;
			in.ledDrive = snapshot.vp.ledDrive;
			in.sourceResolution = snapshot.vp.sourceResolution;
			in.presentation = host.presentation;
			in.renderStall = host.renderStall;
			in.content = dialog.content;
			in.motionIntent = dialog.motionIntent;
			in.blackIntent = dialog.blackIntent;
			in.displayIntent = dialog.displayIntent;
		}
		return VpStatusText::CrashStateRendererLines(snapshot.rendererPresent, in,
			[narrow](const std::wstring& text) { return narrow(text); });
	}

	Pairs Bundle(const Snapshot& snapshot, const HostLines& host, NarrowFn narrow)
	{
		VpStatusText::BundleInputs<wchar_t> in;
		in.presentation = host.presentation;
		in.dejudder = snapshot.vp.dejudder;
		in.fallbacks = snapshot.vp.fallbacks;
		in.renderStall = host.renderStall;
		in.outputMode = host.outputMode;
		in.resync = snapshot.vp.resync;
		in.resyncEvents = snapshot.vp.resyncEvents;
		in.appearance = snapshot.vp.appearance;
		in.btbWtw = snapshot.vp.btbWtw;
		in.sceneCuts = snapshot.vp.sceneCuts;
		in.temporalDetail = snapshot.vp.temporalDetail;
		in.fastObjects = snapshot.vp.fastObjects;
		in.lowLatency = snapshot.vp.lowLatency;
		in.grainSeparation = snapshot.vp.grainSeparation;
		in.outputDepth = snapshot.vp.outputDepth;
		in.hdr10Plus = snapshot.vp.hdr10Plus;
		in.camera = snapshot.vp.camera;
		in.skeleton = snapshot.vp.skeleton;
		return VpStatusText::BundleRendererSettings(in,
			[narrow](const std::wstring& text) { return narrow(text); });
	}
}
