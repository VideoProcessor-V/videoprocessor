// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// VP-V status and control methods on VpvHostAccess::RendererState plus the thin
// VpvHostAccess::* static ABI bridge dispatchers (declared in VpvLvrSeam.h).
// Included ONCE at the bottom of LvrHostAccess.inl; zero LibplaceboVideoRenderer::*
// out-of-line method definitions.
#pragma once

#include <VP-V/core/RunningPathwayLatch.h>
#include <VP-V/core/WarmupWorkerReaper.h>

// Dynamic Drive (WP-15): what the host adapter needs from this renderer, built per call.
LedDrive::HostContext VpvHostAccess::RendererState::DynamicDriveContext() const
{
	LedDrive::HostContext context;
	if (std::shared_ptr<ImplState> impl = FindImplShared())
	{
		context.frame = &impl->dynamicDrive;
		context.implInitialized = m_implInitialized.load(std::memory_order_acquire);
		context.projectorAllowed =
			impl->pipelineSlots.Runs(PipelineSlots::Id::DriveProjectorControl);
		context.lastRenderStartedTick =
			impl->libplaceboRenderStartedTick.load(std::memory_order_acquire);
		context.ownerKeepAlive = std::move(impl);
	}
	if (const std::shared_ptr<IdleRepaintBridge> bridge = m_idleRepaintBridge)
	{
		context.requestIdleNeutralRepaint = [bridge]() {
			std::lock_guard<std::mutex> guard(bridge->mutex);
			if (!bridge->alive || !bridge->queueChanged)
				return;
			if (bridge->queueMutex)
			{
				// S1 (F131): set pending under the queue lock so WaitForDequeueLocked never misses a wake-up.
				std::lock_guard<std::mutex> queueGuard(*bridge->queueMutex);
				bridge->pending.store(true, std::memory_order_release);
			}
			else
			{
				bridge->pending.store(true, std::memory_order_release);
			}
			bridge->queueChanged->notify_all();
		};
	}
	return context;
}

// RS-232 connection test: stop the LED drive (it restores full light and
// closes the port), unless video is playing; ResumeLedDriveAfterTest starts it
// again from the saved settings.
bool VpvHostAccess::RendererState::GetCalibrationOutput(
	Calibration::PatternOutputInfo& info) const
{
	info = Calibration::PatternOutputInfo();
	auto setReason = [&info](const char* text) {
		strncpy_s(info.reason, sizeof(info.reason), text, _TRUNCATE);
	};
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || !m_implInitialized.load(std::memory_order_acquire))
	{
		setReason("the VP Renderer is not running (start VP with any source)");
		return false;
	}
	if (m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
	{
		setReason("the VP Renderer is not rendering (start VP with any source)");
		return false;
	}
	return impl->calibrationHost.CollectOutputInfo(
		impl->renderMutex,
		m_calibrationPatternActive.load(std::memory_order_acquire),
		[this, impl]() -> CalibrationLutHost::OutputFacts {   // runs with renderMutex held
			double hz = impl->renderLoadDisplayRefreshHz.load(std::memory_order_acquire);
			if (!(hz > 0.0))
				hz = MonitorRefreshHz(m_videoHwnd);
			const bool limitedLevels =
				impl->bill.EncodingLevels(impl->actualOutput.encoding) == PL_COLOR_LEVELS_LIMITED;
			const int resolvedBits = impl->resolvedOutputBitDepth.load(std::memory_order_acquire);
			const std::string effectiveBitDepth =
				(!impl->pipelineSlots.OriginalPathway() && resolvedBits > 0)
					? std::to_string(resolvedBits)
					: impl->activeSettings.displayBitDepth;
			return {
				impl->negotiatedSwapchainFormat,
				effectiveBitDepth,
				limitedLevels,
				impl->bill.TargetIsBt2020(),
				hz,
				impl->swapchain != nullptr && !impl->outputResourcesRetired
			};
		},
		info);
}

bool VpvHostAccess::RendererState::SetCalibrationPattern(
	const Calibration::PatternRequest& request, CString& reason)
{
	reason.Empty();
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl)
	{
		reason = TEXT("the VP Renderer is not running");
		return !request.active;
	}
	if (request.active)
	{
		if (m_state.load(std::memory_order_acquire) != ::RendererState::RENDERSTATE_RENDERING)
		{
			reason = TEXT("the VP Renderer is not rendering (start VP with any source)");
			return false;
		}
	}
	return impl->calibrationHost.SetPatterns(
		request,
		m_calibrationPatternActive,
		{
			[this]() { return m_dynamicDrive.SuspendForCalibration(DynamicDriveContext()); },
			[this](const char* why) { bill.BeginQueueGeneration(why); },
			[this]() { m_queueChanged.notify_all(); },
			[this]() { m_dynamicDrive.ResumeAfterCalibration(DynamicDriveContext()); },
			[impl]() { impl->SyncFallback(FallbackCatalog::Released("calibration patch")); }
		});
}

void VpvHostAccess::RendererState::EndCalibrationPatternsForTeardown(ImplState* implHint)
{
	const std::shared_ptr<ImplState> implHold = implHint ? std::shared_ptr<ImplState>() : FindImplShared();
	ImplState* const impl = implHint ? implHint : implHold.get();
	CalibrationLutHost::EndPatternsForTeardown(
		impl ? &impl->calibrationHost : nullptr,
		m_calibrationPatternActive,
		{
			[this]() { return m_dynamicDrive.SuspendForCalibration(DynamicDriveContext()); },
			[this](const char* why) { bill.BeginQueueGeneration(why); },
			[this]() { m_queueChanged.notify_all(); },
			[this]() { m_dynamicDrive.ResumeAfterCalibration(DynamicDriveContext()); },
			[impl]() { if (impl) impl->SyncFallback(FallbackCatalog::Released("calibration patch")); }
		});
}

bool VpvHostAccess::RendererState::SuspendLedDriveForTest(CString& reason)
{
	reason.Empty();
	std::string why;
	const bool suspended = m_dynamicDrive.SuspendForTest(DynamicDriveContext(), why);
	if (!suspended)
		reason = CString(why.c_str());
	return suspended;
}

// Integration 2026-10-17: the forced shutdown's LED stop. The render state lock may be
// held by the blocked retirement, so the module comes from the render loop's atomic copy
// (or the host adapter's when the lock is free at once). Stop() restores full light.
bool VpvHostAccess::RendererState::StopLedDriveForShutdown()
{
	// Only the render side's module copy and a lock that is free at once (never pipelineSlots:
	// the render thread may be rebuilding it while a blocked retirement holds the state lock).
	LedDrive::HostContext context;
	if (std::shared_ptr<ImplState> impl = FindImplShared())
	{
		context.frame = &impl->dynamicDrive;
		context.ownerKeepAlive = std::move(impl);
	}
	return m_dynamicDrive.StopForShutdown(context);
}

void VpvHostAccess::RendererState::ResumeLedDriveAfterTest()
{
	m_dynamicDrive.ResumeAfterTest(DynamicDriveContext());
}

bool VpvHostAccess::RendererState::GetDejudderStatus(CString& status) const
{
	status.Empty();
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || impl->unattachedOriginalLock.load(std::memory_order_acquire) || impl->pipelineSlots.OriginalPathway())
		return false;
	std::lock_guard<std::mutex> guard(impl->dejudderStatusMutex);
	if (impl->dejudderStatus.empty())
		return false;
	status = CString(impl->dejudderStatus.c_str());
	return true;
}

bool VpvHostAccess::RendererState::GetFallbacksStatus(CString& status) const
{
	status.Empty();
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl)
		return false;
	const bool originalPath = m_unattachedOriginalLock.load(std::memory_order_acquire) ||
		impl->unattachedOriginalLock.load(std::memory_order_acquire) ||
		impl->pipelineSlots.OriginalPathway();
	std::vector<FallbackStatus::Entry> merged;
	if (!originalPath)
	{
		merged = impl->fallbacks.Entries();
		const FallbackCatalog::Decision retireFb = VpWarmupReaper::RetireFallbackDecision(impl->warmupReaperOwnerId);
		if (retireFb.engaged)
			FallbackStatus::MergeEntry(merged, { retireFb.id, retireFb.reason });
		std::vector<std::string> extra;
		RendererExtension::CollectStatusLines(
			RendererExtension::StatusKind::Fallbacks,
			impl.get(),
			extra);
		FallbackStatus::MergeStatusLines(merged, extra);
	}
	const std::string line = FallbackStatus::Format(merged);
	status = CString(line.c_str());
	return true;
}

// VP-V (WP-11): the renderer's VP lines through the generic module status entry; the keys and
// format live in src/VP-V/core/StatusText.h, the lines come from the getters above.
bool VpvHostAccess::RendererState::GetModuleStatus(
	const char* module, CString& status) const
{
	std::wstring text;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	const bool answered = VpStatusText::RendererModuleStatus<wchar_t>(
		module,
		[this, impl](VpStatusText::RendererLines<wchar_t>& lines)
		{
			CString line;   // read after each getter (argument order is unspecified)
			const auto take = [&line](VpStatusText::Line<wchar_t>& to, bool known) {
				to.Set(known, line.GetString());
			};
			const bool originalPath = m_unattachedOriginalLock.load(std::memory_order_acquire) ||
				!impl ||
				impl->unattachedOriginalLock.load(std::memory_order_acquire) ||
				impl->pipelineSlots.OriginalPathway();
			take(lines.fallbacks, GetFallbacksStatus(line));
			if (!originalPath)
			{
				take(lines.dejudder, GetDejudderStatus(line));
				take(lines.ledDrive, GetLedDriveStatus(line));
				take(lines.sourceResolution, GetSourceResolutionStatus(line));
			}
			if (impl && !originalPath)
			{
				// FP4: temporal detail's read path, shown only while it is on (known = false otherwise: the module text is unchanged when off)
				const std::string tdLine = impl->tdHost.StatusShown();
				if (!tdLine.empty())
				{
					const CString td(tdLine.c_str());
					lines.temporalDetail.Set(true, td.GetString());
				}
				// Wave B: fast objects tracker, shown only while fast_objects is on (known = false otherwise: unchanged when off)
				const std::string foLine = impl->fastObjectsHost.StatusShown();
				if (!foLine.empty())
				{
					const CString fo(foLine.c_str());
					lines.fastObjects.Set(true, fo.GetString());
				}
				// Wave B (T-A3): low-latency mode & slip status (Games / Competitive only)
				const std::string llLine = impl->LowLatencyStatusShown();
				if (!llLine.empty())
				{
					const CString ll(llLine.c_str());
					lines.lowLatency.Set(true, ll.GetString());
				}
				// Wave B (T-A4): temporal grain separation status (on only)
				const std::string gsLine = impl->GrainSeparationStatusShown();
				if (!gsLine.empty())
				{
					const CString gs(gsLine.c_str());
					lines.grainSeparation.Set(true, gs.GetString());
				}
				// Wave B (T-A5): output-depth auto-match status (VP-V only)
				const std::string odLine = impl->OutputDepthStatusShown();
				if (!odLine.empty())
				{
					const CString od(odLine.c_str());
					lines.outputDepth.Set(true, od.GetString());
				}
				// Wave B (T-A6): HDR10+ dynamic display mapping & DTM fallback status (auto only)
				const std::string hdr10pLine = impl->dvStage.Hdr10PlusStatusShown();
				if (!hdr10pLine.empty())
				{
					const CString hdr10p(hdr10pLine.c_str());
					lines.hdr10Plus.Set(true, hdr10p.GetString());
				}
				// CF-1 FIX1 SHOULD 5: colour.appearance in Ctrl+I, OFF included (silent on Original)
				const CString appearance(impl->dvStage.AppearanceStatusShown().c_str());
				lines.appearance.Set(true, appearance.GetString());
				// A2: silent on Original
				const CString btbWtw(
					impl->extendedRange.StatusShown(&impl->passTimerHook).c_str());
				lines.btbWtw.Set(true, btbWtw.GetString());
				// P6-CUTLAW: the scene seam follows U7 on this pathway; shown once the seam has run
				const auto& sa = impl->vpv.sourceAnalysis;
				if (sa.statusSeen.load(std::memory_order_relaxed))
				{
					const CString sceneCuts(BillSceneCutsStatusText(
						sa.statusU7Cuts.load(std::memory_order_relaxed), sa.statusUnanswered.load(std::memory_order_relaxed)).c_str());
					lines.sceneCuts.Set(true, sceneCuts.GetString());
				}
				// CAMERA-BUILD-SPEC-2 s7: "Camera:" status line (on / none: <reason>; absent when camera_model = off or Original).
				if (impl->vpvSettings.sceneCameraModel)
				{
					const std::string camLine = impl->SceneCameraStatusShown();
					if (!camLine.empty())
					{
						const CString cam(camLine.c_str());
						lines.camera.Set(true, cam.GetString());
					}
				}
				std::vector<std::string> extensionLines;
				RendererExtension::CollectStatusLines(
					RendererExtension::StatusKind::Lines, impl.get(), extensionLines);
				VpStatusText::SetExtensionLines(
					lines,
					extensionLines,
					[](const std::string& s) {
						return std::wstring(CString(s.c_str()).GetString());
					});
			}
		},
		text);
	status = text.c_str();
	return answered;
}

bool VpvHostAccess::RendererState::InvokeModuleCommand(
	const char* module, const char* command, CString& reply)
{
	std::string text;
	// Fix soak-shader: the render-thread shader-compile counter (any thread; atomics). Not a hub module: it needs the renderer's own state.
	const std::shared_ptr<ImplState> counted = FindImplShared();
	{
		const bool unattachedLocked = !Vpv::IsAttached() ||
			m_unattachedOriginalLock.load(std::memory_order_acquire) ||
			(counted && counted->unattachedOriginalLock.load(std::memory_order_acquire));
		bool pathwayCmdRecognized = false;
		bool isOriginalPath = true;
		const bool synced = Vpv::RunningPathway::HandleSyncModuleCommand(
			module, command, unattachedLocked, &bill, pathwayCmdRecognized, isOriginalPath);
		if (pathwayCmdRecognized)
		{
			if (!synced)
				return false;
			if (counted)
			{
				std::lock_guard<std::mutex> pubLock(counted->publishedVpvMutex);
				if (counted->pipelineSlots.OriginalPathway() == isOriginalPath)
				{
					counted->publishedOriginalPathway = isOriginalPath;
					if (counted->publishedVpvAvailable)
						counted->publishedVpvSettings.pipelineOriginalPathway = isOriginalPath;
				}
			}
			reply = TEXT("status=ok");
			return true;
		}
	}
	if (module && command && std::string(module) == "capture_scope_test")
	{
		if (!VpDiagnostics::IsTestHarnessProcess())
		{
			reply = TEXT("status=unavailable");
			return false;
		}
		if (!counted)
		{
			reply = TEXT("status=no_impl");
			return false;
		}
		const std::string cmd(command);
		if (cmd == "anchor_only")
		{
			counted->captureAnchorOnly.store(true, std::memory_order_release);
			reply = TEXT("status=ok");
			return true;
		}
		if (cmd == "any_present")
		{
			counted->captureAnchorOnly.store(false, std::memory_order_release);
			reply = TEXT("status=ok");
			return true;
		}
		reply = TEXT("status=invalid");
		return false;
	}
	if (module && command && std::string(module) == "repeat_reuse_test")
	{
		if (!VpDiagnostics::IsTestHarnessProcess())
		{
			reply = TEXT("status=unavailable");
			return false;
		}
		const std::string cmd(command);
		const std::string prefix = "inject_cadence_repeats ";
		if (cmd.compare(0, prefix.size(), prefix) == 0)
		{
			try
			{
				const std::string arg = cmd.substr(prefix.size());
				size_t consumed = 0;
				const long parsed = std::stol(arg, &consumed);
				// Derived bound: 8x VpRepeatReuse::kRepeatObservationWindowFrames (8) = 64 repeats max
				// (~1 second at 60 Hz); out-of-range counts are rejected visibly instead of silently clamped.
				constexpr long kMaxTestInjectCadenceRepeats =
					static_cast<long>(VpRepeatReuse::kRepeatObservationWindowFrames) * 8L;
				if (consumed == arg.size() && parsed >= 1 && parsed <= kMaxTestInjectCadenceRepeats)
				{
					m_testInjectCadenceRepeats.store(static_cast<uint32_t>(parsed), std::memory_order_release);
					reply = TEXT("status=ok");
					return true;
				}
			}
			catch (const std::exception& e)
			{
				static std::atomic<uint64_t> s_repeatCmdFaults(0);
				const uint64_t n = s_repeatCmdFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
				try
				{
					DebugLog::Log("VP repeat reuse test: inject_cadence_repeats parse failed (count=%llu): %s",
						static_cast<unsigned long long>(n),
						e.what() ? e.what() : "unknown");
				}
				catch (...) {}
			}
			catch (...)
			{
				static std::atomic<uint64_t> s_repeatCmdUnknownFaults(0);
				const uint64_t n = s_repeatCmdUnknownFaults.fetch_add(1u, std::memory_order_relaxed) + 1u;
				try
				{
					DebugLog::Log("VP repeat reuse test: inject_cadence_repeats parse failed with unknown exception (count=%llu)",
						static_cast<unsigned long long>(n));
				}
				catch (...) {}
			}
		}
		reply = TEXT("status=invalid");
		return false;
	}
	if (counted && module && command && std::string(module) == "shader_compile" && std::string(command) == "stats")
	{
		reply = CString(VpShaderCompile::FormatStats(counted->shaderCompile.Snapshot()).c_str());
		return true;
	}
	// CF-D C (tools): the PassTimers readout for the VpScaleRender bench (cost mode). Served by the render thread (PassTimerHook::RequestReadout);
	// an empty answer is a failure the caller must report, never a zero.
	if (module && command && std::string(module) == "pass_timers" && std::string(command) == "readout")
	{
		const std::shared_ptr<ImplState> timed = FindImplShared();
		reply = timed ? CString(timed->passTimerHook.RequestReadout(5000).c_str()) : CString();
		return !reply.IsEmpty();
	}
	if (module && command && std::string(module) == "vpv_rule_vars")
	{
		const std::string cmd(command);
		if (cmd.compare(0, 4, "set ") == 0)
		{
			Vpv::ProfileRules::RuleVariables vars;
			if (Vpv::ProfileRules::ParseRuleVariables(cmd.substr(4), vars))
			{
				{
					std::lock_guard<std::mutex> lock(m_ruleContextMutex);
					m_ruleVariables = vars;
				}
				Vpv::ProfileRules::SetActiveRuleVariables(vars);
				reply = TEXT("ok");
				return true;
			}
		}
		reply = TEXT("invalid");
		return false;
	}
	if (module && command && std::string(module) == "choice_notices" && std::string(command) == "read")
	{
		const std::string notices =
			"invalid=" + InvalidChoice::SessionText() + "\nretired=" + RetiredChoice::SessionText();
		reply = CString(notices.c_str());
		return true;
	}
	const std::shared_ptr<ImplState> cmdImpl = FindImplShared();
	const bool handled = RendererExtension::CommandFor(cmdImpl.get(), module, command, text);
	reply = CString(text.c_str());
	return handled;
}

// feat/dv-l8 WIP (plugin API 43): the dv_compare_capture shortcut (DvCompareCapture.h).
bool VpvHostAccess::RendererState::ToggleDvCompareCapture(CString& status)
{
	status.Empty();
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl)
		return false;
	std::string reply;
	if (!impl->captures.Invoke(DvCompareCapture::kCommand, reply))
		return false;
	status = CString(reply.c_str());
	return true;
}

bool VpvHostAccess::RendererState::GetLedDriveStatus(CString& status) const
{
	status.Empty();
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	// Intentionally allow attached OriginalPathway() to report m_dynamicDrive.StatusText() ("off" when detached,
	// matching DynamicDriveHost.h:165 and GAP-04 in-instance round-trip contract); only unattachedOriginalLock returns false.
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (impl && impl->unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	status = CString(m_dynamicDrive.StatusText().c_str());
	return true;
}

bool VpvHostAccess::RendererState::GetSourceResolutionStatus(CString& status) const
{
	status.Empty();
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || impl->unattachedOriginalLock.load(std::memory_order_acquire) || impl->pipelineSlots.OriginalPathway())
		return false;
	const auto& monitor = impl->vpv.sourceAnalysis.sourceMonitor;
	const std::string selection = monitor.Selection();
	std::string line = SourceResolutionMonitor::Describe(
		monitor.Read(), monitor.AutoRatio(), selection == "auto");
	line += "; source_resolution " + selection;
	std::string p0Line;   // R4a (resync_event on): the per-axis re-base and its source-time fades
	if (impl->rebaseP0Status.Text(p0Line))
		line += "; " + p0Line;
	status = CString(line.c_str());
	return true;
}

bool VpvHostAccess::RendererState::GetContentIntentStatus(
	ContentIntentStatus& status) const
{
	status = {};
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || impl->unattachedOriginalLock.load(std::memory_order_acquire) || impl->pipelineSlots.OriginalPathway())
		return false;
	status = impl->contentIntent->Status();
	return status.enabled;
}

// Intent interpreter items 2-5 (2026-10-17): what the GUI shows (stats overlay,
// crash state, log). False when every one of the four functions is off.
bool VpvHostAccess::RendererState::GetIntentStatus(IntentStatus& status) const
{
	status = {};
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return false;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || impl->unattachedOriginalLock.load(std::memory_order_acquire) || impl->pipelineSlots.OriginalPathway())
		return false;
	status.motion = impl->vpv.motion.intent.intentInterpreter->MotionStatus();
	auto& ledIntent = impl->vpv.led.intent;
	std::lock_guard<std::mutex> guard(ledIntent.intentMutex);
	if (ledIntent.intentBlackPublished != BlackIntentMode::Off)
	{
		status.black = ledIntent.blackIntentStatus;
		status.black.mode = ledIntent.intentBlackPublished;
	}
	if (ledIntent.intentDisplayPublished)
	{
		status.display = ledIntent.displayIntentStatus;
		status.display.enabled = true;
	}
	return status.motion.enabled ||
		status.black.mode != BlackIntentMode::Off || status.display.enabled;
}

// The GUI's [ambient] detector reading, about once a second (IRenderer contract).
void VpvHostAccess::RendererState::SetAmbientLux(
	double lux, bool valid, double nowSeconds)
{
	if (m_unattachedOriginalLock.load(std::memory_order_acquire))
		return;
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (!impl || impl->unattachedOriginalLock.load(std::memory_order_acquire) || impl->pipelineSlots.OriginalPathway())
		return;
	auto& ledIntent = impl->vpv.led.intent;
	std::lock_guard<std::mutex> guard(ledIntent.intentMutex);
	if (!ledIntent.roomLightFeed)
		return;
	if (valid && std::isfinite(lux))
		ledIntent.ambientFilter.AddReading(lux < 0.0 ? 0.0 : lux, nowSeconds);
	else
		ledIntent.ambientFilter.Tick(nowSeconds);
	// CF-1 CAM-2: the one filter, published as the room_light product.
	ledIntent.roomLight.Publish(RoomLight::MakeRecord(ledIntent.ambientFilter, 0));
}

// =========================================================================
// Cross-TU ABI bridge static dispatchers (declared in VpvLvrSeam.h)
// =========================================================================

bool VpvHostAccess::GetModuleStatus(
	const LibplaceboVideoRenderer& r, const char* module, CString& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status.Empty();
		return false;
	}
	return rs->GetModuleStatus(module, status);
}

bool VpvHostAccess::InvokeModuleCommand(
	LibplaceboVideoRenderer& r, const char* module, const char* command, CString& reply)
{
	return VpvHostStore::RendererOf(r).InvokeModuleCommand(module, command, reply);
}

bool VpvHostAccess::GetDejudderStatus(
	const LibplaceboVideoRenderer& r, CString& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status.Empty();
		return false;
	}
	return rs->GetDejudderStatus(status);
}

bool VpvHostAccess::GetSourceResolutionStatus(
	const LibplaceboVideoRenderer& r, CString& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status.Empty();
		return false;
	}
	return rs->GetSourceResolutionStatus(status);
}

bool VpvHostAccess::GetFallbacksStatus(
	const LibplaceboVideoRenderer& r, CString& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status.Empty();
		return false;
	}
	return rs->GetFallbacksStatus(status);
}

bool VpvHostAccess::GetLedDriveStatus(
	const LibplaceboVideoRenderer& r, CString& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status.Empty();
		return false;
	}
	return rs->GetLedDriveStatus(status);
}

bool VpvHostAccess::SuspendLedDriveForTest(
	LibplaceboVideoRenderer& r, CString& reason)
{
	return VpvHostStore::RendererOf(r).SuspendLedDriveForTest(reason);
}

void VpvHostAccess::ResumeLedDriveAfterTest(LibplaceboVideoRenderer& r)
{
	VpvHostStore::RendererOf(r).ResumeLedDriveAfterTest();
}

bool VpvHostAccess::StopLedDriveForShutdown(LibplaceboVideoRenderer& r)
{
	RendererState* rs = VpvHostStore::FindRenderer(&r);
	return rs ? rs->StopLedDriveForShutdown() : true;
}

bool VpvHostAccess::GetIntentStatus(
	const LibplaceboVideoRenderer& r, IntentStatus& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status = {};
		return false;
	}
	return rs->GetIntentStatus(status);
}

bool VpvHostAccess::GetContentIntentStatus(
	const LibplaceboVideoRenderer& r, ContentIntentStatus& status)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		status = {};
		return false;
	}
	return rs->GetContentIntentStatus(status);
}

void VpvHostAccess::SetAmbientLux(
	LibplaceboVideoRenderer& r, double lux, bool valid, double nowSeconds)
{
	VpvHostStore::RendererOf(r).SetAmbientLux(lux, valid, nowSeconds);
}

bool VpvHostAccess::GetCalibrationOutput(
	const LibplaceboVideoRenderer& r, Calibration::PatternOutputInfo& info)
{
	const RendererState* rs = VpvHostStore::FindRenderer(&r);
	if (!rs)
	{
		info = Calibration::PatternOutputInfo();
		strncpy_s(
			info.reason,
			sizeof(info.reason),
			"the VP Renderer is not running (start VP with any source)",
			_TRUNCATE);
		return false;
	}
	return rs->GetCalibrationOutput(info);
}

bool VpvHostAccess::SetCalibrationPattern(
	LibplaceboVideoRenderer& r,
	const Calibration::PatternRequest& request,
	CString& reason)
{
	return VpvHostStore::RendererOf(r).SetCalibrationPattern(request, reason);
}

bool VpvHostAccess::SupportsTimedFileFrames(const LibplaceboVideoRenderer&)
{
	return true;
}

void VpvHostAccess::OnTimedVideoFrame(
	LibplaceboVideoRenderer& r, VideoFrame& videoFrame, const FileFrameTiming& timing)
{
	VpvHostStore::RendererOf(r).OnTimedVideoFrame(videoFrame, timing);
}

bool VpvHostAccess::WaitForFileFrameSlot(
	LibplaceboVideoRenderer& r, uint32_t timeoutMs)
{
	return VpvHostStore::RendererOf(r).WaitForFileFrameSlot(timeoutMs);
}

void VpvHostAccess::CancelFileFrameWait(LibplaceboVideoRenderer& r)
{
	VpvHostStore::RendererOf(r).CancelFileFrameWait();
}

void VpvHostAccess::SetQueueDelayBudget(LibplaceboVideoRenderer& r, int totalMs)
{
	VpvHostStore::RendererOf(r).SetQueueDelayBudget(totalMs);
}

void VpvHostAccess::SetActivePictureLookaheadAutomatic(
	LibplaceboVideoRenderer& r, bool automatic)
{
	VpvHostStore::RendererOf(r).m_activePictureLookaheadAutomatic.store(
		automatic, std::memory_order_release);
}

bool VpvHostAccess::ToggleDvCompareCapture(
	LibplaceboVideoRenderer& r, CString& status)
{
	return VpvHostStore::RendererOf(r).ToggleDvCompareCapture(status);
}

void VpvHostAccess::RendererState::NoteNextFrameHdr10Plus(const Hdr10PlusMetadata& meta)
{
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (impl && impl->pipelineSlots.OriginalPathway())
		return;
	std::lock_guard<std::mutex> guard(m_pendingHdr10PlusMutex);
	if (meta.valid)
	{
		m_pendingHdr10Plus = meta;
		m_hasPendingHdr10Plus = true;
	}
	else
	{
		m_pendingHdr10Plus = Hdr10PlusMetadata{};
		m_hasPendingHdr10Plus = false;
	}
}

bool VpvHostAccess::RendererState::NoteNextFrameHdr10PlusT35(const uint8_t* data, size_t size)
{
	const std::shared_ptr<ImplState> impl = FindImplShared();
	if (impl && impl->pipelineSlots.OriginalPathway())
		return false;
	Hdr10PlusMetadata parsed;
	if (!data || size == 0 || !Hdr10PlusParser::ParseT35(data, size, parsed) || !parsed.valid)
	{
		ClearPendingHdr10Plus();
		return false;
	}
	NoteNextFrameHdr10Plus(parsed);
	return true;
}

void VpvHostAccess::RendererState::ClearPendingHdr10Plus()
{
	std::lock_guard<std::mutex> guard(m_pendingHdr10PlusMutex);
	m_pendingHdr10Plus = Hdr10PlusMetadata{};
	m_hasPendingHdr10Plus = false;
}

bool VpvHostAccess::RendererState::ConsumePendingHdr10Plus(Hdr10PlusMetadata& out)
{
	std::lock_guard<std::mutex> guard(m_pendingHdr10PlusMutex);
	if (!m_hasPendingHdr10Plus)
	{
		out = Hdr10PlusMetadata{};
		return false;
	}
	out = m_pendingHdr10Plus;
	m_pendingHdr10Plus = Hdr10PlusMetadata{};
	m_hasPendingHdr10Plus = false;
	return out.valid;
}

void VpvHostAccess::NoteNextFrameHdr10Plus(
	LibplaceboVideoRenderer& r, const Hdr10PlusMetadata& meta)
{
	if (OriginalPathwayOf(r))
		return;
	VpvHostStore::RendererOf(r).NoteNextFrameHdr10Plus(meta);
}

bool VpvHostAccess::NoteNextFrameHdr10PlusT35(
	LibplaceboVideoRenderer& r, const uint8_t* data, size_t size)
{
	if (OriginalPathwayOf(r))
		return false;
	return VpvHostStore::RendererOf(r).NoteNextFrameHdr10PlusT35(data, size);
}

void VpvHostAccess::ClearPendingHdr10Plus(LibplaceboVideoRenderer& r)
{
	if (RendererState* rs = VpvHostStore::FindRenderer(&r))
		rs->ClearPendingHdr10Plus();
}
