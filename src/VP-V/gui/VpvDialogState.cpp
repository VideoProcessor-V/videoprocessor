// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

#include <pch.h>

#include "VideoProcessorDlg.h"
#include "VpvDialogState.h"

void CVideoProcessorDlg::InitDialogExtensionState()
{
	if (!m_extensionState)
	{
		m_extensionState = std::make_shared<VpvGuiInternal::DialogState>();
		auto& s = VpvGuiInternal::StateOf(m_extensionState);
		s.activityToast.SetRendererProvider([this]()
		{
			return std::atomic_load_explicit(&m_videoRenderer, std::memory_order_acquire);
		});
	}
}

void CVideoProcessorDlg::ClearStagedExtensionSettings()
{
	if (!m_extensionState)
		return;
	auto& s = VpvGuiInternal::StateOf(m_extensionState);
	s.stagedAmbient = Ambient::Settings();
	s.stagedStateReport = StateReportSettings::Settings();
	s.stagedActivityToast = VpvActivityToast::Config();
}
