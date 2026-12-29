// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only

// CORE-3 RUNTIME reds (spec: core2-3-spec.md, "Red tests"): the skeleton and the camera link must apply
// what the renderer last APPLIED, not re-read the configuration FILE at every non-settings reconcile (GpuCreated, a raise change, a
// tap loss). These compile against c9a7edae8 unchanged (no new API) and fail there at runtime: every reconcile calls the loader.
//
//   T1a  raise / withdrawal reconciles after SettingsApplied read no file          (red on c9a7: loader called per reconcile)
//   T1b  the tap-loss reconcile after SettingsApplied reads no file                (red on c9a7)
//   T1c  GpuCreated after SettingsApplied reads no file and keeps the applied lane (red on c9a7; also the S1 leak through GpuCreated)
//   T2a  a file change after the apply does not leak through a raise withdrawal    (red on c9a7: the lane is rebuilt from the file)
//   T2b  a file change after the apply does not leak through a tap-loss reconcile  (red on c9a7: the lane is torn down by the file)
//   T3   the camera link keeps camera_link / camera_ahead_fit across GpuCreated    (red on c9a7: torn down by the file)
//   FC   fail-closed regression (skeleton and camera): a rejected vpv.cfg on the fallback read still shows its error
//        (GREEN on c9a7 and must stay green)
// Negative controls run on the SAME module object: a later SettingsApplied WITHOUT applied sections (the spec's fallback path) reads
// the file once and follows it, which proves the file really says something else and that the loader is wired.
//
// Assumed signatures: none new in this file (public API of c9a7edae8 only).
//
// "The lane is on" is SkeletonModule::Active (the state Reconcile sets), never LaneOf: LaneOf returns the lane BUNDLE, which
// SkeletonModule::Begin builds only once the tap has delivered a source frame (st.srcW / srcH from OnSource) and the shared seal
// holds an Indicator. This rig feeds no source frame, so LaneOf stays null whether the lane is on or off.

#include "Core3AppliedSettingsRig.h"

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

namespace Core3AppliedSettingsTestsNs
{
	using namespace Core3Rig;

	const char* const kLaneOff = "[vpv.skeleton]\nanalysis_lane=off\n";
	const char* const kLaneOn = "[vpv.skeleton]\nanalysis_lane=on\n";

	TEST_CLASS(Core3SkeletonAppliedSettingsTests)
	{
	public:
		// T1a: after SettingsApplied, the raise and the withdrawal reconciles (ReconcileIfRaiseMoved at Begin) read no file.
		TEST_METHOD(Core3_T1a_RaiseAndWithdrawalReconcilesReadNoFileAfterSettingsApplied)
		{
			Rig rig(kLaneOff);
			rig.ResyncApply("on");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.skLoads.load(), L"SettingsApplied without applied sections reads the file once (the loader is wired)");
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"applied: analysis_lane off");
			int owner = 0;
			rig.sk.SetRaisingExternalDemand(rig.Host(), &owner, RaisingConsumers(), {}, "CORE-3 raise");
			rig.Frame(1);
			rig.Frame(2);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"the raise reconcile ran: the lane is raised on");
			Assert::AreEqual(1, rig.skLoads.load(), L"the raise reconcile must not read the file");
			rig.sk.ClearExternalDemand(rig.Host(), &owner);
			rig.Frame(3);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"the withdrawal reconcile ran: back to the applied off");
			Assert::AreEqual(1, rig.skLoads.load(), L"the withdrawal reconcile must not read the file");
		}

		// T1b: after SettingsApplied, the tap-loss reconcile on the render thread (OnFrame, epoch moved, tap gone) reads no file.
		TEST_METHOD(Core3_T1b_TapLossReconcileReadsNoFileAfterSettingsApplied)
		{
			Rig rig(kLaneOn);
			rig.ResyncApply("on");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.skLoads.load(), L"SettingsApplied reads the file once");
			Assert::IsTrue(rig.sk.Active(rig.Host()) && rig.sk.TapRegistered(rig.Host()), L"applied: lane on, tap registered");
			rig.Frame(1);
			Tap::Unregister(rig.Host());   // the tap is lost
			Assert::IsFalse(rig.sk.TapRegistered(rig.Host()), L"precondition: the tap is gone");
			EpochBump bump;
			rig.Frame(2);
			Assert::IsTrue(rig.sk.TapRegistered(rig.Host()), L"the tap-loss reconcile ran: the tap is registered again");
			Assert::AreEqual(1, rig.skLoads.load(), L"the tap-loss reconcile (render thread) must not read the file");
		}

		// T1c (+ S1 through GpuCreated): a GpuCreated after SettingsApplied reads no file and keeps the applied lane although the file
		// now says off. Negative control on the same module: the next SettingsApplied (no applied sections) reads the file and follows it.
		// CPU only: "Gpu" is the GpuCreated lifecycle event in the name; the rig passes no device (f.gpu / f.device null).
		BEGIN_TEST_METHOD_ATTRIBUTE(Core3_T1c_GpuCreatedAfterApplyReadsNoFileAndKeepsTheAppliedLane)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Core3_T1c_GpuCreatedAfterApplyReadsNoFileAndKeepsTheAppliedLane)
		{
			Rig rig(kLaneOn);
			rig.ResyncApply("on");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"applied: lane on");
			Assert::AreEqual(1, rig.skLoads.load());
			rig.cfg.WriteHost(kLaneOff);   // saved but never applied (for example rejected by the live reload)
			rig.SkLife(RE::Lifecycle::GpuCreated);
			Assert::AreEqual(1, rig.skLoads.load(), L"the GpuCreated reconcile must not read the file");
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"the GpuCreated reconcile keeps the applied lane (the file is not applied)");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(2, rig.skLoads.load(), L"negative control: SettingsApplied without sections reads the file");
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"negative control: and follows it (the file really says off)");
		}

		// T2a (S1): the file is saved with analysis_lane=on after the renderer applied off; a raise and its withdrawal must return to the
		// APPLIED off, not to the file's on.
		TEST_METHOD(Core3_T2a_AFileChangeAfterApplyDoesNotLeakThroughARaiseWithdrawal)
		{
			Rig rig(kLaneOff);
			rig.ResyncApply("on");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			rig.Frame(1);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"applied: analysis_lane off");
			rig.cfg.WriteHost(kLaneOn);   // saved, not applied
			int owner = 0;
			rig.sk.SetRaisingExternalDemand(rig.Host(), &owner, RaisingConsumers(), {}, "CORE-3 raise");
			rig.Frame(2);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"the raise reconcile ran");
			Assert::AreEqual(std::string("CORE-3 raise"), rig.sk.RaiseReasonOf(rig.Host()));
			rig.sk.ClearExternalDemand(rig.Host(), &owner);
			rig.Frame(3);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"withdrawn: the APPLIED off is back; the unapplied file must not build the lane");
			Assert::IsFalse(rig.sk.TapRegistered(rig.Host()), L"lane not active: its source tap is gone");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"negative control: an apply of the file turns the lane on (the file really says on)");
		}

		// T2b (S1): the file is saved with analysis_lane=off after the renderer applied on; the tap-loss reconcile must keep the applied
		// lane and register the tap again, not tear the lane down from the file.
		TEST_METHOD(Core3_T2b_AFileChangeAfterApplyDoesNotLeakThroughATapLossReconcile)
		{
			Rig rig(kLaneOn);
			rig.ResyncApply("on");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			rig.Frame(1);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"applied: lane on");
			rig.cfg.WriteHost(kLaneOff);   // saved, not applied
			Tap::Unregister(rig.Host());
			Assert::IsFalse(rig.sk.TapRegistered(rig.Host()), L"precondition: the tap is gone");
			EpochBump bump;
			rig.Frame(2);
			Assert::IsTrue(rig.sk.Active(rig.Host()), L"the tap-loss reconcile keeps the APPLIED lane (the file is not applied)");
			Assert::IsTrue(rig.sk.TapRegistered(rig.Host()), L"the tap-loss reconcile ran: the tap is registered again");
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"negative control: an apply of the file turns the lane off (the file really says off)");
		}

		// FC (regression, green on c9a7): no applied sections and a rejected vpv.cfg: the fallback read fails closed and the error is shown.
		TEST_METHOD(Core3_FC_SkeletonFallbackReadStillFailsClosedOnARejectedSidecar)
		{
			Rig rig(kLaneOn);
			rig.cfg.WriteVpv("[vpv\nbroken_header\n");
			const std::string err = rig.cfg.EffectiveLoadError();
			rig.SkLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.skLoads.load(), L"the fallback path read the file");
			Assert::IsFalse(rig.sk.Active(rig.Host()), L"fail-closed: no lane from a rejected configuration");
			Assert::IsTrue(Has(rig.SkLines(RE::StatusKind::Fallbacks), err), L"the sidecar error is carried to the Fallbacks status");
		}
	};

	TEST_CLASS(Core3CameraAppliedSettingsTests)
	{
	public:
		// T3: the camera link applied with camera_link=report and camera_ahead_fit=on keeps that state across a later GpuCreated
		// (a -1 reconcile) although the file now says off; no file read. Negative control: SettingsApplied follows the file.
		// CPU only: "Gpu" is the GpuCreated lifecycle event in the name; the rig passes no device (f.gpu / f.device null).
		BEGIN_TEST_METHOD_ATTRIBUTE(Core3_T3_CameraKeepsTheAppliedLinkAcrossAGpuCreatedReconcile)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(Core3_T3_CameraKeepsTheAppliedLinkAcrossAGpuCreatedReconcile)
		{
			// Owner 28 Dec 2026 camera spec (CAMERA-BUILD-SPEC-2 s2): legacy camera_link never starts the old camera
			// (Active == false, CoreOf == nullptr); GpuCreated (-1 reconcile) still keeps the cached applied settings
			// and retired-key fallbacks without re-reading disk until the next SettingsApplied.
			Rig rig("[vpv.skeleton]\ncamera_link=report\n[vpv.camera]\ncamera_ahead_fit=on\n");
			rig.ResyncApply("on");
			rig.CamLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.camLoads.load(), L"SettingsApplied reads the file once (the loader is wired)");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"retired legacy camera never starts");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()), L"retired legacy camera never builds a core");
			Assert::IsTrue(rig.cam.CameraSettingsOf(rig.Host()).aheadFit, L"applied: camera_ahead_fit on");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), "camera_link, camera_ahead_fit: no longer used"),
				L"applied retired keys surface visibly");
			rig.cfg.WriteHost("[vpv.skeleton]\ncamera_link=off\n");   // saved, not applied
			rig.CamLife(RE::Lifecycle::GpuCreated);
			Assert::AreEqual(1, rig.camLoads.load(), L"the GpuCreated reconcile must not read the file");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"retired legacy camera stays inactive");
			Assert::IsNull(rig.cam.CoreOf(rig.Host()), L"no legacy core");
			Assert::IsTrue(rig.cam.CameraSettingsOf(rig.Host()).aheadFit, L"the APPLIED camera_ahead_fit stays cached across GpuCreated");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), "camera_link, camera_ahead_fit: no longer used"),
				L"cached retired-key report stays across GpuCreated");
			rig.CamLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(2, rig.camLoads.load(), L"negative control: SettingsApplied without sections reads the file");
			Assert::IsFalse(rig.cam.CameraSettingsOf(rig.Host()).aheadFit, L"negative control: file now omits camera_ahead_fit");
			Assert::IsTrue(rig.CamLines(RE::StatusKind::Fallbacks).empty(), L"negative control: file says camera_link=off so retired fallback clears");
		}

		// FC (regression, green on c9a7): the camera's fallback read still fails closed on a rejected vpv.cfg and shows the error.
		TEST_METHOD(Core3_FC_CameraFallbackReadStillFailsClosedOnARejectedSidecar)
		{
			Rig rig("[vpv.skeleton]\ncamera_link=report\n");
			rig.cfg.WriteVpv("[vpv\nbroken_header\n");
			const std::string err = rig.cfg.EffectiveLoadError();
			rig.CamLife(RE::Lifecycle::SettingsApplied, 0);
			Assert::AreEqual(1, rig.camLoads.load(), L"the fallback path read the file");
			Assert::IsFalse(rig.cam.Active(rig.Host()), L"fail-closed: no camera link from a rejected configuration");
			Assert::IsTrue(Has(rig.CamLines(RE::StatusKind::Fallbacks), err), L"the sidecar error is carried to the Fallbacks status");
		}
	};
}
