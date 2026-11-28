// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

void CVideoProcessorDlg::InitDialogExtensionState()
{
	if (!m_extensionState)
		m_extensionState = std::make_shared<VpvGuiInternal::DialogState>();
}

void CVideoProcessorDlg::ClearStagedExtensionSettings()
{
	if (!m_extensionState)
		return;
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	s.stagedAmbient = Ambient::Settings();
	s.stagedStateReport = StateReportSettings::Settings();
}
