// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// VP-V's rows of the Scaling profile cards inside the detached VP-V Settings dialog (backed strictly
// by vpv.cfg; never mutates Bill's live chroma_upscaler or dithering combos or injects items into
// them; Original pathway = Bill's own untouched controls on VP Renderer > Scaling / Quality):
//
//   Scaling unit, card "chroma":  VP-V's chroma upscaler list (key chroma_upscaler, object name
//                                 config.vprenderer.scaling.chroma_upscaler.vpv; Bill's own five-value
//                                 control stays untouched on his page), chroma_upscale_vp, downscale_light.
//   Output unit, card "dither":   VP-V's Dithering list (key dithering, object name
//                                 config.vprenderer.scaling.dithering.vpv, its Auto status); Bill's
//                                 four-value Dithering control stays untouched on his page.
//
// UI thread only; C++14.

#include <QComboBox>
#include <QFormLayout>
#include <QLabel>
#include <QObject>
#include <QString>
#include <QWidget>
#include <VP-V/modules/control/config/config_pages/VpvDitherChoiceSet.h>
#include <VP-V/modules/control/config/config_pages/VpvSection.h>
#include <functional>
#include <vector>

namespace Vpv
{
	namespace ScalingRowsDetail
	{
		// Renames a VP-V control of one of Bill's keys (and its Reset button) so his own control keeps
		// the key's plain object name.
		inline void RenameVpv(QComboBox* combo)
		{
			const QString billName = combo->objectName();
			if (QWidget* row = combo->parentWidget())
				if (auto* reset = row->findChild<QWidget*>(billName + QStringLiteral(".reset_override")))
					reset->setObjectName(billName + QStringLiteral(".vpv.reset_override"));
			if (auto* reset = combo->findChild<QWidget*>(billName + QStringLiteral(".reset_override")))
				reset->setObjectName(billName + QStringLiteral(".vpv.reset_override"));
			combo->setObjectName(billName + QStringLiteral(".vpv"));
		}

		inline QFormLayout* NewForm(QWidget* body)
		{
			auto* form = new QFormLayout(body);
			form->setContentsMargins(0, 0, 0, 0);
			form->setVerticalSpacing(8);
			return form;
		}
	}

	// Builds VP-V's detached Scaling / Dithering unit cards backed strictly by vpv.cfg (zero
	// mutation or item injection on Bill's live controls).
	template <class AddChoice, class AddAutoStatus, class MarkCost>
	void AddVpvScalingRows(QFormLayout*& form, AddChoice& addChoice, AddAutoStatus& addRendererAutoStatus,
		MarkCost&& markGpuCost, const std::function<QString(const QString&)>& friendlyLabel, std::vector<UnitCard>& cards)
	{
		using namespace ScalingRowsDetail;
		QFormLayout* const bills = form;
		const QString scalingNote = QStringLiteral(
			"These rows edit the selected Scaling profile in vpv.cfg (leaving Bill's VideoProcessor.cfg controls untouched).");

		// ---- Scaling unit: chroma and scaling light ----
		{
			auto* body = new QWidget;
			form = NewForm(body);
			auto* chromaUpscaler = addChoice(QStringLiteral("Chroma upscaler (VP-V list)"),
				QStringLiteral("chroma_upscaler"), { QStringLiteral("AUTO"),
				QStringLiteral("catmull_rom"), QStringLiteral("lanczos"), QStringLiteral("ewa_lanczos"),
				QStringLiteral("ewa_lanczossharp"), QStringLiteral("upscaler"), QStringLiteral("bicubic"),
				QStringLiteral("bilinear") });
			chromaUpscaler->setItemText(chromaUpscaler->findData(QStringLiteral("upscaler")),
				QStringLiteral("Same as the upscaler (the earlier behaviour)"));
			chromaUpscaler->setToolTip(QStringLiteral(
				"How the colour planes of 4:2:0 / 4:2:2 video are brought up to the picture's size before the "
				"main scaling. Auto = Catmull-Rom: on real footage it looked identical to the polar EWA Lanczos "
				"filter at about a seventh of its GPU time. 'Same as the "
				"upscaler' is the previous behaviour (EWA Lanczos sharp with High quality, the costliest). "
				"Saved strictly in vpv.cfg for the VP-V pathway; Original pathway uses Bill's Chroma upscaler in VideoProcessor.cfg."));
			// Measured 4K30 laptop chroma upscale cost: 0.65 ms (docs/audit/laptop-4k30-budget-2026-10-17.md:28 -> "++").
			markGpuCost(form, chromaUpscaler, 0.65, true);
			RenameVpv(chromaUpscaler);
			auto* downscaleLight = addChoice(QStringLiteral("Downscale light"),
				QStringLiteral("downscale_light"), { QStringLiteral("linear"), QStringLiteral("gamma") });
			downscaleLight->setToolTip(QStringLiteral(
				"Light domain for frames that are downscaled. Linear is libplacebo's default; "
				"gamma matches madVR's SSIM look. On the VP-V pathway, Auto downscaler defaults to lanczos (Original pathway: hermite)."));
			auto* upscaleLight = addChoice(QStringLiteral("Upscale light"),
				QStringLiteral("upscale_light"), { QStringLiteral("linear"), QStringLiteral("gamma") });
			upscaleLight->setToolTip(QStringLiteral(
				"Light domain for frames that are upscaled. Currently inactive; enabled when adaptive upscale or hybrid scalers are active."));
			upscaleLight->setEnabled(false);
			auto* note = new QLabel(scalingNote);
			note->setWordWrap(true);
			form->addRow(note);
			// VP-V's text about Bill's Debanding (his control on his page keeps his own text).
			auto* deband = new QLabel(QStringLiteral(
				"Bill's Debanding (VP Renderer > Scaling / Quality) is libplacebo's debander (smooths steps in skies and shadows); Auto "
				"lets libplacebo decide. While VP's own grain-safe debander runs ('VP deband' Auto or On, with 'VP deband "
				"replaces libplacebo's'), libplacebo's automatic deband is switched off because it thins fine grain; an "
				"explicit Standard or Light is kept."));
			deband->setObjectName(QStringLiteral("vpv.scaling.deband.note"));
			deband->setWordWrap(true);
			form->addRow(deband);
			cards.push_back({ QStringLiteral("scaling"), QStringLiteral("chroma"), QStringLiteral("Chroma and scaling light"),
				QStringLiteral("VP-V's chroma and scaling light choices in vpv.cfg. Original pathway: Bill's Chroma upscaler on VP Renderer > Scaling / Quality."), body, false });
		}

		// ---- Scaling unit (Advanced): VP chroma repair & single enlargement (2026-12-26 RELEASE) ----
		{
			auto* body = new QWidget;
			form = NewForm(body);
			auto* chromaRepair = addChoice(QStringLiteral("Chroma repair (slot 70)"),
				QStringLiteral("chroma_repair"), { QStringLiteral("off"), QStringLiteral("baseline") });
			chromaRepair->setToolTip(QStringLiteral(
				"Player chroma-upscale undo detector (CR-3a..3e, log-only until approved) plus empty bit-exact CR-2 slot. "
				"Off by default; live switch without restart. Original pathway bypasses unconditionally."));
			auto* chromaUpscaleVp = addChoice(QStringLiteral("VP chroma upscale"),
				QStringLiteral("chroma_upscale_vp"), { QStringLiteral("steady"), QStringLiteral("lanczos3"), QStringLiteral("off") });
			chromaUpscaleVp->setToolTip(QStringLiteral(
				"Single colour enlargement (slot 120): STEADY (VP-V default ON), Lanczos 3 (BasicChroma, visible fallback "
				"and selectable), or Off (use libplacebo's chroma upscaler above). Live switch without restart. "
				"Original pathway stays Bill's."));
			chromaRepair->setEnabled(true);
			chromaUpscaleVp->setEnabled(true);
			body->setEnabled(true);
			cards.push_back({ QStringLiteral("scaling"), QStringLiteral("chroma_planned"), QStringLiteral("VP chroma repair and upscale"),
				QStringLiteral("VP-V slot 70 player-upscale undo (log-only) and slot 120 single colour enlargement (STEADY default ON; Lanczos 3 fallback)."), body, false });
		}

		// ---- Output unit: dither ----
		{
			auto* body = new QWidget;
			form = NewForm(body);
			auto* dithering = addChoice(QStringLiteral("Dithering (VP-V list)"), QStringLiteral("dithering"),
				{ "blue_noise", "ordered_fixed", "white_noise", "off" });
			// VP-V's full list (Auto, ordered_lut, the error_diffusion_* modes) on its own detached control.
			{
				const QSignalBlocker blocker(dithering);
				Vpv::ApplyDitherChoiceSet(dithering, false, friendlyLabel);
			}
			dithering->setProperty("vpvOwnChoices", true);
			RenameVpv(dithering);
			addRendererAutoStatus(QStringLiteral("dithering"), dithering);
			auto* note = new QLabel(QStringLiteral(
				"Saved strictly in vpv.cfg (Bill's Dithering control stays untouched and only shows 'legacy method' "
				"if a legacy method was previously saved in VideoProcessor.cfg). ") + scalingNote);
			note->setObjectName(QStringLiteral("vpv.output.dither.note"));
			note->setWordWrap(true);
			form->addRow(note);
			cards.push_back({ QStringLiteral("output"), QStringLiteral("dither_choice"), QStringLiteral("Dithering (VP-V list)"),
				QStringLiteral("VP-V's dithering modes in vpv.cfg. Original pathway: Bill's Dithering on VP Renderer > Scaling / Quality."), body, false });
		}
		form = bills;
	}
}
