// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// The Config page providers VP-V registers with the generic Config page host
// (VideoProcessor-Config/ConfigPageHost.h). One call at process start, before the first editor is
// created, registers them in the order their pages take in the editor: a sub-page appears in the
// stack in registration order, ahead of the master VP-V page (VpvConfigPages.h).
// Idempotent. Nothing here runs unless a process calls it, so an editor without the call is Bill's.

#include <VP-V/modules/drive/led_compensation/config_ui/LedDrivePage.h>
#include <VP-V/modules/output/calibration_lut/config_ui/CalibrationPage.h>
#include <VP-V/modules/control/config/config_pages/VpvQueueBillGrey.h>

namespace Vpv
{
	// GEM-040: re-applies VP-V's managed-control greying after every Rendering profile load/reload
	// through OnBillField (without setting derivedSetting, so save-time freeze keeps working).
	// Implemented in VpvSection.cpp.
	class ManagedBillGrey final : public ConfigPageHost::IConfigPageProvider
	{
	public:
		const char* ProviderName() const override { return "VP-V managed Bill grey-out"; }
		void OnBillField(const QString& sectionPrefix, const QString& key, QWidget* widget,
			ConfigPageHost::ConfigFormApi& api) override;
	};

	inline ManagedBillGrey& ManagedBillGreyInstance()
	{
		static ManagedBillGrey instance;
		return instance;
	}

	inline void RegisterConfigProviders() noexcept
	{
		// Dynamic Drive first, then Calibration: the stack order is Dynamic Drive, Calibration, VP-V.
		if (!ConfigPageHost::Find<LedDrivePage>())
			ConfigPageHost::Register(&LedDrivePageInstance());
		if (!ConfigPageHost::Find<CalibrationPage>())
			ConfigPageHost::Register(&CalibrationPageInstance());
		// Bill's Queue page: his controls that VP-V's queue settings override are greyed with a pointer.
		if (!ConfigPageHost::Find<QueueBillGrey>())
			ConfigPageHost::Register(&QueueBillGreyInstance());
		// Bill's Rendering page: re-apply managed greying on every profile load without touching derivedSetting.
		if (!ConfigPageHost::Find<ManagedBillGrey>())
			ConfigPageHost::Register(&ManagedBillGreyInstance());
	}
}
