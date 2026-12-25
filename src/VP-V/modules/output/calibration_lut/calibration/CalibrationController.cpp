// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include "CalibrationController.h"
#include "AmbientCheck.h"
#include "CalibrationSimulation.h"
#include "HdrVerify.h"
#include "TranscriptRecorder.h"

#include <VP-V/modules/colour/appearance/AmbientConfig.h>
#include <VP-V/modules/drive/projector_control/LedDriveArbiter.h>
#include <VP-V/modules/drive/projector_control/SerialPort.h>

#include <ConfigFile.h>
#include <IRenderer.h>
#include <VP-V/abi/VpvHostCalls.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>

#include <cctype>
#include <sstream>

namespace Calibration
{
	bool IsSpectralSampleFile(const std::string& path)
	{
		if (path.size() < 5)
			return false;
		std::string extension = path.substr(path.size() - 5);
		for (char& c : extension)
			c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
		return extension == ".ccss";
	}

	namespace
	{
		std::string Escape(const std::string& text)
		{
			std::string out;
			for (const char c : text)
			{
				if (c == '\\') out += "\\\\";
				else if (c == '\n') out += "\\n";
				else if (c != '\r') out.push_back(c);
			}
			return out;
		}

		std::wstring Wide(const std::string& text)
		{
			if (text.empty()) return std::wstring();
			int n = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), static_cast<int>(text.size()), nullptr, 0);
			const UINT page = n > 0 ? CP_UTF8 : CP_ACP;
			n = MultiByteToWideChar(page, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
			std::wstring out(static_cast<size_t>((std::max)(n, 0)), L'\0');
			if (n > 0) MultiByteToWideChar(page, 0, text.data(), static_cast<int>(text.size()), &out[0], n);
			return out;
		}

		std::string FolderOf(const std::string& path)
		{
			const size_t slash = path.find_last_of("\\/");
			return slash == std::string::npos ? std::string(".") : path.substr(0, slash);
		}

		bool MeasuringStep(SessionStep step)
		{
			return step == SessionStep::OpeningMeter || step == SessionStep::MeterCalibration ||
				step == SessionStep::Placement || step == SessionStep::WarmUp || step == SessionStep::Measuring ||
				step == SessionStep::Verifying || step == SessionStep::UserAction;
		}
	}

	// ------------------------------------------------------------- sink

	RendererPatternSink::RendererPatternSink(RendererFn r) : renderer(std::move(r)) {}

	bool RendererPatternSink::GetOutput(PatternOutputInfo& info)
	{
		std::lock_guard<std::mutex> guard(mutex);
		info = PatternOutputInfo();
		if (blocked)
		{
			strncpy_s(info.reason, sizeof(info.reason), "the VP Renderer restarted", _TRUNCATE);
			return false;
		}
		const std::shared_ptr<IVideoRenderer> current = renderer ? renderer() : nullptr;
		if (!current)
		{
			strncpy_s(info.reason, sizeof(info.reason), "no renderer is running (start VP with any source)", _TRUNCATE);
			return false;
		}
		const bool ok = VpvCalls::GetCalibrationOutput(current.get(), info);
		format = info;
		return ok;
	}

	bool RendererPatternSink::RendererAttached()
	{
		std::lock_guard<std::mutex> guard(mutex);
		return !blocked && renderer && renderer();
	}

	bool RendererPatternSink::Show(const PatternRequest& request, std::string& error)
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (blocked) { error = "the VP Renderer restarted"; return !request.active; }
		const std::shared_ptr<IVideoRenderer> current = renderer ? renderer() : nullptr;
		if (!current) { error = "no renderer is running"; return !request.active; }
		CString reason;
		const bool ok = VpvCalls::SetCalibrationPattern(current.get(), request, reason);
		if (!ok) error = std::string(CStringA(reason).GetString());
		else last = request;
		return ok;
	}

	void RendererPatternSink::Block()
	{
		std::lock_guard<std::mutex> guard(mutex);
		blocked = true;
	}

	bool RendererPatternSink::Showing(Vec3& device)
	{
		std::lock_guard<std::mutex> guard(mutex);
		if (!last.active || !(format.codeBits == 8 || format.codeBits == 10)) return false;
		SimulatedScreen screen(format);
		device = screen.DeviceForContainer(last.patch);
		return true;
	}

	// ------------------------------------------------------- controller

	CalibrationController::CalibrationController(Hooks h) : hooks(std::move(h))
	{
		if (!hooks.clock)
		{
			systemClock = CreateSystemClock();
			hooks.clock = systemClock.get();
		}
	}

	CalibrationController::~CalibrationController()
	{
		Shutdown();
	}

	bool CalibrationController::Active() const
	{
		std::lock_guard<std::mutex> guard(mutex);
		return starting || (session && !session->Finished());
	}

	void CalibrationController::JoinWorker()
	{
		std::thread finished;
		{
			std::lock_guard<std::mutex> guard(mutex);
			finished.swap(worker);
		}
		if (finished.joinable()) finished.join();
	}

	void CalibrationController::Shutdown()
	{
		stopping.store(true);
		std::shared_ptr<ICalibrationRun> current;
		std::shared_ptr<RendererPatternSink> currentSink;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (starting)
				startCancel = true;
			current = session;
			currentSink = sink;
		}
		if (current) current->Cancel();
		JoinWorker();
		// The session's destructor returns the renderer to video when it can.
		{
			std::lock_guard<std::mutex> guard(mutex);
			session.reset();
		}
		if (currentSink) currentSink->Block();
		std::thread probeWorker;
		{
			std::lock_guard<std::mutex> guard(probeMutex);
			probeWorker.swap(probeThread);
		}
		if (probeWorker.joinable()) probeWorker.join();
	}

	void CalibrationController::RendererGoing()
	{
		std::shared_ptr<ICalibrationRun> current;
		std::shared_ptr<RendererPatternSink> currentSink;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (starting)
				startCancel = true;
			current = session;
			currentSink = sink;
		}
		if (current && !current->Finished())
		{
			DebugLog::Log("Calibration: the renderer is being replaced; the run is cancelled");
			current->Cancel();
		}
		if (currentSink) currentSink->Block();   // waits for a call in progress
	}

	void CalibrationController::StartProbe(const std::string& argyllPath)
	{
		std::lock_guard<std::mutex> guard(probeMutex);
		if (probeRunning) return;
		if (probeThread.joinable()) probeThread.join();
		probeRunning = true;
		probeDone = false;
		probeThread = std::thread([this, argyllPath]()
		{
			const ArgyllProbe result = ProbeArgyll(Wide(argyllPath));
			DebugLog::Log("Calibration: Argyll probe found=%d ran=%d version=%s instruments=%zu",
				result.found ? 1 : 0, result.ran ? 1 : 0, result.usage.version.c_str(), result.usage.instruments.size());
			std::lock_guard<std::mutex> g(probeMutex);
			probe = result;
			probeRunning = false;
			probeDone = true;
		});
	}

	std::string CalibrationController::StatusText()
	{
		SessionStatus status;
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (starting)
			{
				status.kind = startingKind;
				status.step = SessionStep::OpeningMeter;
				status.message = "starting";
			}
			else if (startFailed)
				status = startFailure;
			else if (session)
			{
				session->Touch();
				status = session->Status();
			}
		}
		std::string text = FormatStatus(status);
		std::lock_guard<std::mutex> guard(probeMutex);
		text += std::string("probe: ") + (probeRunning ? "running" : probeDone ? "done" : "idle") + "\n";
		if (probeDone)
		{
			text += "probe_found: " + std::string(probe.found ? "1" : "0") + "\n";
			text += "probe_text: " + Escape(probe.Summary()) + "\n";
			std::string instruments;
			for (const SpotreadInstrument& i : probe.usage.instruments)
				instruments += (instruments.empty() ? "" : "\n") + std::to_string(i.port) + "|" + i.name;
			text += "instruments: " + Escape(instruments) + "\n";
			std::string types;
			for (const SpotreadDisplayType& t : probe.usage.displayTypes)
				types += (types.empty() ? "" : "\n") + t.selector + "|" + t.description;
			text += "display_types: " + Escape(types) + "\n";
		}
		return text;
	}

	std::unique_ptr<IMeter> CalibrationController::CreateMeter(const CalibrationSettings& settings, IPatternSink& patternSink,
		double& floorNits, std::string& error)
	{
		if (hooks.meterFactory)
			return hooks.meterFactory(settings, patternSink, floorNits, error);
		if (settings.meterModel == "simulated")
		{
			floorNits = 0.002;
			RendererPatternSink* rendererSink = dynamic_cast<RendererPatternSink*>(&patternSink);
			SimulatedMeterParams meterParams;
			meterParams.matrixError = SimulatedMeter::MatrixError(0.01, 7u);
			return std::unique_ptr<IMeter>(new SimulatedScreenMeter(
				[rendererSink](Vec3& device) { return rendererSink && rendererSink->Showing(device); },
				SimulatedDisplayParams(), meterParams, hooks.clock));
		}
		std::string searched;
		const std::wstring spotread = FindSpotread(SystemSearchEnvironment(Wide(settings.argyllPath)), searched);
		if (spotread.empty())
		{
			error = ArgyllInstallGuidance(searched);
			return nullptr;
		}
		if (!ConPtyAvailable())
		{
			error = "This Windows has no pseudo-console (Windows 10 version 1809 or newer is needed for spotread).";
			return nullptr;
		}
		std::string description;
		{
			std::lock_guard<std::mutex> guard(probeMutex);
			for (const SpotreadInstrument& i : probe.usage.instruments)
				if (settings.meterPort == 0 ? description.empty() : i.port == settings.meterPort)
					description = i.name;
		}
		const MeterModel* model = ResolveMeterModel(settings.meterModel, description);
		floorNits = model ? model->floorNits : GenericFloorNits();
		SpotreadMeterOptions options;
		options.spotread = spotread;
		options.arguments.port = settings.meterPort;
		options.arguments.displayType = settings.displayType;
		options.arguments.spectralCorrection = settings.spectralCorrection;
		options.arguments.refreshMode = settings.refreshMode == RefreshMode::Refresh ? 1 :
			settings.refreshMode == RefreshMode::NonRefresh ? 2 : 0;
		options.readTimeoutSeconds = settings.readTimeoutSeconds;
		options.openTimeoutSeconds = (std::max)(60.0, static_cast<double>(settings.readTimeoutSeconds));
		options.instrumentName = model ? model->label : description.empty() ? std::string("ArgyllCMS meter") : description;
		if (!settings.spectralCorrection.empty() && model && !model->acceptsCcss)
		{
			if (IsSpectralSampleFile(settings.spectralCorrection))
			{
				error = std::string(model->label) + " takes a .ccmx correction matrix, not a .ccss spectral sample set.";
				return nullptr;
			}
		}
		if (settings.recordTranscripts)
		{
			// Phase 2: the real meter's session in the test-data script format.
			std::string vpRoot;
			{
				std::lock_guard<std::mutex> guard(mutex);
				vpRoot = currentVpRoot;
			}
			const std::string folder = !settings.transcriptFolder.empty() ? settings.transcriptFolder :
				(vpRoot.empty() ? std::string(".") : vpRoot) + "\\luts\\calibration\\transcripts";
			ISessionClock* clock = hooks.clock;
			const std::string meterName = options.instrumentName;
			std::string version;
			{
				std::lock_guard<std::mutex> guard(probeMutex);
				version = probe.usage.version;
			}
			auto counter = std::make_shared<int>(0);
			return std::unique_ptr<IMeter>(new SpotreadMeter(options, [folder, clock, meterName, version, counter]()
			{
				const RunTimestamp stamp = clock->LocalTime();
				std::string name = TranscriptFileName(meterName, stamp.Format());
				if ((*counter)++ > 0) name.insert(name.size() - 4, "-" + std::to_string(*counter));
				std::vector<std::string> header = {
					"Recorded by VideoProcessor (record_transcripts) " + stamp.Format(),
					"meter: " + meterName,
					"ArgyllCMS spotread version: " + (version.empty() ? std::string("unknown (press Detect first)") : version) };
				return std::unique_ptr<ITerminal>(new RecordingTerminal(CreateConPtyTerminal(), folder + "\\" + name, header));
			}));
		}
		return std::unique_ptr<IMeter>(new SpotreadMeter(options, [] { return CreateConPtyTerminal(); }));
	}

	std::string CalibrationController::Start(const std::string& arguments, std::string& error)
	{
		{
			std::lock_guard<std::mutex> guard(mutex);
			if (starting || (session && !session->Finished()))
			{
				error = "A calibration is already running.";
				return std::string();
			}
		}
		JoinWorker();
		std::string kind = "calibration";
		ArgumentValue(arguments, "kind", kind);
		if (kind != "calibration" && kind != "led" && kind != "ambient" && kind != "hdr_verify")
		{
			error = "Unknown calibration run '" + kind + "' (calibration, led, ambient or hdr_verify).";
			return std::string();
		}
		// Quick checks on the RPC thread (a local file read, no devices): the settings must be valid
		// and the LED run's ports must not clash. Everything that waits (the spotread search over the
		// drives, opening the projector, the sensor and the meter) runs on the worker below.
		ConfigFile hostConfig;
		const std::string requested = hooks.configPath ? hooks.configPath() : std::string();
		if (!hostConfig.Load(requested.empty() ? ConfigFile::DEFAULT_FILENAME : requested, ConfigFile::ReadPolicy::Fresh))
		{
			error = "VideoProcessor could not read its configuration.";
			return std::string();
		}
		ConfigFile config;
		std::string sidecarErr;
		if (!Vpv::SidecarConfig::LoadEffective(hostConfig, config, nullptr, &sidecarErr))
		{
			error = sidecarErr.empty() ? "VideoProcessor could not read vpv.cfg." : sidecarErr;
			return std::string();
		}
		std::vector<std::string> validationWarnings;
		std::string validation;
		if (!ValidateConfigForRuntime(config, validationWarnings, validation))
		{
			error = "The [calibration] settings are invalid: " + validation;
			return std::string();
		}
		for (const std::string& w : validationWarnings)
			DebugLog::Log("Calibration: %s", w.c_str());
		PendingStart pending;
		pending.kind = kind;
		pending.settings = ReadSettings(config);
		const CalibrationSettings& settings = pending.settings;
		SessionEnvironment& environment = pending.environment;
		environment.configPath = hostConfig.GetLoadedPath().empty() ? requested : hostConfig.GetLoadedPath();
		environment.vpRoot = FolderOf(environment.configPath);
		environment.activeColorSection = hooks.activeColorProfile ? hooks.activeColorProfile() : std::string();
		environment.activeDisplaySection = hooks.activeDisplayProfile ? hooks.activeDisplayProfile() : std::string();
		environment.displayName = !settings.displayName.empty() ? settings.displayName :
			hooks.displayName ? hooks.displayName() : std::string();

		// Phase 2: the Dynamic Drive run needs the projector's RS-232 connection (and optionally the
		// fast sensor on its own port).
		if (kind == "led")
		{
			pending.projectorConfig = LedDrive::ReadProjectorConfig(config);
			pending.ledConfig = LedDrive::ReadLedDriveConfig(config);
			if (!hooks.projectorFactory && ConfigFile::NormalizeName(pending.projectorConfig.protocol) != "barco_ascii")
			{
				error = "The Dynamic Drive characterisation needs the projector's RS-232 connection: set [projector.default] "
					"protocol to barco_ascii and its port (Config > Dynamic Drive).";
				return std::string();
			}
			if (!settings.ledSensorPort.empty())
			{
				Ambient::Settings ambient;
				std::string ambientError;
				Ambient::Read(config, ambient, ambientError);
				if (ConfigFile::NormalizeName(settings.ledSensorPort) == ConfigFile::NormalizeName(pending.projectorConfig.port))
				{
					error = "led_sensor_port " + settings.ledSensorPort + " is the projector's RS-232 port; the fast light "
						"sensor needs its own port.";
					return std::string();
				}
				if (ambient.mode == Ambient::Mode::Sensor &&
					ConfigFile::NormalizeName(settings.ledSensorPort) == ConfigFile::NormalizeName(ambient.port))
				{
					error = "led_sensor_port " + settings.ledSensorPort + " is the room light sensor's port, which VP holds "
						"while [ambient] mode is sensor. Use another port, or set [ambient] mode to manual for this run.";
					return std::string();
				}
			}
		}

		stopping.store(false);
		{
			std::lock_guard<std::mutex> guard(mutex);
			currentVpRoot = environment.vpRoot;
			starting = true;
			startCancel = false;
			startingKind = kind;
			startFailed = false;
			try
			{
				worker = std::thread([this, pending]() { RunWorker(pending); });
			}
			catch (...)
			{
				starting = false;
				startFailed = true;
				throw;
			}
		}
		return StatusText();
	}

	void CalibrationController::RunWorker(const PendingStart& pending)
	{
		const std::string& kind = pending.kind;
		const CalibrationSettings& settings = pending.settings;
		std::string error;
		const auto fail = [this, &kind](const std::string& message)
		{
			DebugLog::Log("Calibration: %s could not start: %s", kind.c_str(), message.c_str());
			std::lock_guard<std::mutex> guard(mutex);
			starting = false;
			startFailed = true;
			startFailure = SessionStatus();
			startFailure.kind = kind;
			startFailure.step = SessionStep::Failed;
			startFailure.message = message;
		};

		std::unique_ptr<IProjectorControl> projector;
		std::unique_ptr<ITimedLightSensor> fastSensor;
		if (kind == "led")
		{
			if (hooks.projectorFactory)
				projector = hooks.projectorFactory(pending.projectorConfig, error);
			else
				projector.reset(new DriverProjectorControl(pending.projectorConfig, LedDrive::ArbitratedSerialPortFactory()));
			if (!projector)
			{
				fail(error.empty() ? "the projector connection could not be opened" : error);
				return;
			}
			if (!settings.ledSensorPort.empty())
			{
				if (hooks.sensorFactory)
					fastSensor = hooks.sensorFactory(settings, error);
				else
					fastSensor.reset(new SerialTimedLightSensor(settings.ledSensorPort, settings.ledSensorBaud,
						[] { return LedDrive::CreateWin32SerialPort(); }, SerialTimedLightSensor::Clock()));
				if (!fastSensor && !error.empty())
				{
					fail(error);
					return;
				}
			}
		}

		auto newSink = std::make_shared<RendererPatternSink>(hooks.renderer);
		{
			std::lock_guard<std::mutex> guard(mutex);
			sink = newSink;
			if (startCancel || stopping.load())
			{
				newSink->Block();
				sink.reset();
				starting = false;
				startFailed = true;
				startFailure = SessionStatus{};
				startFailure.kind = kind;
				startFailure.step = SessionStep::Cancelled;
				startFailure.message = "Calibration cancelled.";
				return;
			}
		}
		double floor = 0.0;
		std::unique_ptr<IMeter> meter = CreateMeter(settings, *newSink, floor, error);
		if (!meter)
		{
			fail(error);
			return;
		}
		std::shared_ptr<ICalibrationRun> newSession;
		if (kind == "led")
			newSession = std::make_shared<LedCharacterizationRun>(settings, pending.environment, std::move(meter), floor, *newSink,
				*hooks.clock, std::move(projector), std::move(fastSensor), pending.projectorConfig, pending.ledConfig);
		else if (kind == "ambient")
			newSession = std::make_shared<AmbientCheckRun>(settings, pending.environment, std::move(meter), floor, *newSink,
				*hooks.clock, hooks.roomLux);
		else if (kind == "hdr_verify")
			newSession = std::make_shared<HdrVerifyRun>(settings, pending.environment, std::move(meter), floor, *newSink, *hooks.clock);
		else
			newSession = std::make_shared<CalibrationSession>(settings, pending.environment, std::move(meter), floor, *newSink,
				*hooks.clock);
		newSession->Start();
		if (newSession->Finished())
		{
			fail(newSession->Status().message);
			return;
		}
		bool cancel = false;
		{
			std::lock_guard<std::mutex> guard(mutex);
			// The old session first: its destructor may still use its own sink.
			session = newSession;
			sink = newSink;
			starting = false;
			cancel = startCancel;
		}
		if (cancel) newSession->Cancel();
		DebugLog::Log("Calibration: started %s (plan %s, meter %s, display kind %s)", kind.c_str(), ToString(settings.plan),
			settings.meterModel.c_str(), ToString(settings.displayKind));
		while (!stopping.load())
		{
			if (!newSession->Step()) break;
			const SessionStep step = newSession->Status().step;
			if (MeasuringStep(step) && newSession->SecondsSinceTouch() > 60.0)
			{
				DebugLog::Log("Calibration: Config has been silent for 60 s; the run is cancelled");
				newSession->Cancel();
			}
		}
		// VP closing mid-run: the run still finishes (LED restore, patterns off).
		if (!newSession->Finished())
		{
			newSession->Cancel();
			newSession->Step();
		}
		const SessionStatus final = newSession->Status();
		DebugLog::Log("Calibration: finished %s (%s) %s", final.kind.c_str(), ToString(final.step), final.message.c_str());
		if (final.step == SessionStep::Applied && hooks.applied) hooks.applied();
	}

	std::string CalibrationController::Handle(const std::string& command, const std::string& arguments)
	{
		std::string error;
		if (command == "status") return StatusText();
		if (command == "detect")
		{
			ConfigFile hostConfig;
			std::string argyllPath;
			const std::string requested = hooks.configPath ? hooks.configPath() : std::string();
			if (hostConfig.Load(requested.empty() ? ConfigFile::DEFAULT_FILENAME : requested, ConfigFile::ReadPolicy::Fresh))
			{
				ConfigFile effectiveConfig;
				std::string sidecarErr;
				if (!Vpv::SidecarConfig::LoadEffective(hostConfig, effectiveConfig, nullptr, &sidecarErr))
				{
					const std::string msg = sidecarErr.empty()
						? "VideoProcessor could not read vpv.cfg."
						: sidecarErr;
					DebugLog::Log("Calibration: detect failed to read sidecar config: %s", msg.c_str());
					return "error: " + Escape(msg) + "\n" + StatusText();
				}
				argyllPath = ReadSettings(effectiveConfig).argyllPath;
			}
			else if (Vpv::SidecarConfig::SidecarExistsFor(requested))
			{
				ConfigFile sidecarConfig;
				const std::string vpvPath = Vpv::SidecarConfig::ResolveVpvConfigPath(requested);
				if (!sidecarConfig.Load(vpvPath, ConfigFile::ReadPolicy::Fresh) || !sidecarConfig.GetWarnings().empty())
				{
					const std::string msg = !sidecarConfig.GetWarnings().empty()
						? ("vpv.cfg: parse warning in '" + vpvPath + "': " + sidecarConfig.GetWarnings().front())
						: ("vpv.cfg: failed to load '" + vpvPath + "'");
					DebugLog::Log("Calibration: detect failed to read sidecar config: %s", msg.c_str());
					return "error: " + Escape(msg) + "\n" + StatusText();
				}
				argyllPath = ReadSettings(sidecarConfig).argyllPath;
			}
			StartProbe(argyllPath);
			return StatusText();
		}
		if (command == "start")
		{
			const std::string text = Start(arguments, error);
			return error.empty() ? text : "error: " + Escape(error) + "\n" + StatusText();
		}
		std::shared_ptr<ICalibrationRun> current;
		{
			std::lock_guard<std::mutex> guard(mutex);
			current = session;
		}
		bool stillStarting = false;
		if (!current || current->Finished())
		{
			std::lock_guard<std::mutex> guard(mutex);
			stillStarting = starting;
			// The run is still opening its devices: a cancel is kept for the moment it starts.
			if (starting && command == "cancel") startCancel = true;
		}
		if (stillStarting)
			return command == "cancel" ? StatusText() : "error: The calibration is still starting.\n" + StatusText();
		if (!current) return "error: No calibration is running.\n" + StatusText();
		current->SetArguments(arguments);
		if (command == "continue") current->Continue();
		else if (command == "skip") current->Skip();
		else if (command == "cancel") current->Cancel();
		else if (command == "apply") current->Apply();
		else if (command == "discard") current->Discard();
		else return "error: Unknown calibration command.\n" + StatusText();
		return StatusText();
	}
}
