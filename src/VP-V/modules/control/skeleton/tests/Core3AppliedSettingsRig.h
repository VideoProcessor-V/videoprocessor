// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// CORE-3 test rig (tests only): one fake renderer driven through the REAL SkeletonModule, CameraExtension and ResyncExtension, each
// module with its own COUNTING loader over a host configuration in a private temporary directory (so a stray vpv.cfg elsewhere in
// %TEMP% is never read; a sibling vpv.cfg is written only where a test asks for one). Shared by Core3AppliedSettingsTests.cpp
// (runtime reds) and Core3AppliedSectionsTests.cpp (compile-only reds: the new LifecycleFacts::appliedSections field).

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/core/FrameAnalysisStore.h>
#include <VP-V/modules/control/config/VpvSidecarConfig.h>
#include <VP-V/modules/control/skeleton/SkeletonModule.h>
#include <VP-V/modules/control/skeleton/SkeletonSettings.h>
#include <VP-V/modules/input/signal/ResyncExtension.h>
#include <VP-V/modules/input/source_analysis/SourceFrameTap.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraExtension.h>
#include <VP-V/modules/motion/estimation/global_model/link/CameraSettings.h>

#include <atomic>
#include <fstream>
#include <string>
#include <vector>

namespace Core3Rig
{
	namespace RE = RendererExtension;
	namespace Tap = VpFrameAnalysis::SourceFrameTap;
	using Microsoft::VisualStudio::CppUnitTestFramework::Assert;

	inline bool Has(const std::vector<std::string>& lines, const std::string& part)
	{
		for (const std::string& l : lines)
			if (l.find(part) != std::string::npos)
				return true;
		return false;
	}

	// A private directory holding VideoProcessor.cfg (and, on request, a sibling vpv.cfg).
	struct ScopedCfgDir
	{
		std::string dir, hostPath, vpvPath;
		explicit ScopedCfgDir(const std::string& hostText)
		{
			char directory[MAX_PATH] = {}, tmp[MAX_PATH] = {};
			Assert::IsTrue(GetTempPathA(MAX_PATH, directory) != 0);
			Assert::IsTrue(GetTempFileNameA(directory, "vc3", 0, tmp) != 0);
			DeleteFileA(tmp);
			dir = tmp;
			Assert::IsTrue(CreateDirectoryA(dir.c_str(), nullptr) != FALSE);
			hostPath = dir + "\\VideoProcessor.cfg";
			vpvPath = dir + "\\vpv.cfg";
			WriteHost(hostText);
		}
		~ScopedCfgDir()
		{
			DeleteFileA(vpvPath.c_str()); DeleteFileA(hostPath.c_str());
			RemoveDirectoryA(dir.c_str());
		}
		void WriteHost(const std::string& text) const { Write(hostPath, text); }
		void WriteVpv(const std::string& text) const { Write(vpvPath, text); }
		static void Write(const std::string& path, const std::string& text)
		{
			std::ofstream out(path, std::ios::binary | std::ios::trunc);
			Assert::IsTrue(out.is_open());
			out << text;
		}
		// The error the effective (sidecar) load gives for the current files: what fail-closed must show.
		std::string EffectiveLoadError() const
		{
			ConfigFile host, effective;
			Assert::IsTrue(host.Load(hostPath, ConfigFile::ReadPolicy::Fresh));
			std::string err;
			Assert::IsFalse(Vpv::SidecarConfig::LoadEffective(host, effective, nullptr, &err), L"precondition: the sidecar is rejected");
			Assert::IsFalse(err.empty(), L"precondition: the rejection carries an error");
			return err;
		}
	};

	struct FakeRenderer
	{
		VpResync::Shadow resync;
		VpResync::Drive resyncDrive;
		Vpv::Resync::HostBinding binding{ this, resync, resyncDrive };
		FrameAnalysis::Store store{ FrameAnalysis::RingDepth(4, 4) };
	};

	// Bumps the tap's epoch WITHOUT touching this renderer's generation (another owner registers a store): the "look again" that
	// makes an active lane notice a lost tap (SkeletonModule::OnFrame, the tap-loss Reconcile).
	struct EpochBump
	{
		int ownerTag = 0;
		FrameAnalysis::Store other{ FrameAnalysis::RingDepth(4, 4) };
		EpochBump()
		{
			const uint64_t before = Tap::Epoch();
			Tap::SetStore(&ownerTag, &other);
			Assert::IsTrue(Tap::Epoch() != before, L"precondition: the epoch moved");
		}
		~EpochBump() { Tap::SetStore(&ownerTag, nullptr); }
	};

	struct Rig
	{
		explicit Rig(const std::string& hostText)
			: cfg(hostText),
			  sk(Counting(skLoads), [this]() { return clockBase.load() + clockCalls.fetch_add(1); }),
			  cam(Counting(camLoads))
		{
			Tap::SetStore(&r, &r.store);   // the renderer's frame-analysis store (the camera link reads it)
		}
		~Rig()
		{
			Life(RE::Lifecycle::GpuReleased);
			Tap::SetStore(&r, nullptr);
		}

		ScopedCfgDir cfg;
		std::atomic<int> skLoads{ 0 };
		std::atomic<int> camLoads{ 0 };
		std::atomic<uint64_t> clockBase{ 1000 };
		std::atomic<uint64_t> clockCalls{ 0 };
		Vpv::Skeleton::SkeletonModule sk;
		Vpv::Camera::CameraExtension cam;
		Vpv::Resync::ResyncExtension resync;
		FakeRenderer r;

		const void* Host() const { return &r; }

		// The REAL file loader (ConfigFile::Load, Fresh), counted per module.
		Vpv::Skeleton::ConfigLoader Counting(std::atomic<int>& counter)
		{
			std::atomic<int>* n = &counter;
			const std::string* path = &cfg.hostPath;
			return [n, path](ConfigFile& c) { n->fetch_add(1); return c.Load(*path, ConfigFile::ReadPolicy::Fresh); };
		}

		RE::LifecycleFacts Facts(RE::Lifecycle kind, int code) const
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = kind;
			f.code = code; f.value = 0.0;
			return f;
		}
		void SkLife(RE::Lifecycle kind, int code = 0) { RE::LifecycleFacts f = Facts(kind, code); sk.OnLifecycle(f); }
		void CamLife(RE::Lifecycle kind, int code = 0) { RE::LifecycleFacts f = Facts(kind, code); cam.OnLifecycle(f); }
		void Life(RE::Lifecycle kind, int code = 0) { SkLife(kind, code); CamLife(kind, code); }

		void ResyncApply(const char* mode)
		{
			RE::LifecycleFacts f;
			f.host = &r; f.kind = RE::Lifecycle::SettingsApplied;
			f.subject = mode; f.code = 0;
			resync.OnLifecycle(f);
		}

		// One rendered frame for the skeleton: ingress, Begin (the render-thread reconciles run here), AfterRender.
		void Frame(int64_t seq)
		{
			RE::IngressContext in;
			in.host = &r; in.seq = seq;
			in.queueGeneration = 1; in.stateKey = 0x1000;
			in.formatKey = 7; in.frameCounter = seq;
			in.timestamp = seq * 1000; in.ticksPerSecond = 24000;
			in.measuredRateHz = 24.0;
			resync.OnIngress(in);
			clockBase += 40000;   // 25 fps
			RE::FrameContext c;
			c.host = &r; c.phase = RE::FramePhase::Begin;
			c.seq = seq;
			resync.OnFrame(c);
			Assert::IsFalse(sk.OnFrame(c), L"the skeleton never takes a frame over");
			c.phase = RE::FramePhase::AfterRender;
			Assert::IsFalse(sk.OnFrame(c));
		}

		std::vector<std::string> SkLines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			sk.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}
		std::vector<std::string> CamLines(RE::StatusKind kind)
		{
			std::vector<std::string> lines;
			RE::Context c; c.host = &r;
			cam.OnStatus(c, kind, lines, nullptr, nullptr);
			return lines;
		}
	};

	// A raising consumer of P4 (the LED drive's shape): turns an off lane on while declared.
	inline std::vector<VpSkeleton::ConsumerDecl> RaisingConsumers()
	{
		VpSkeleton::ConsumerDecl d;
		d.id = 0x0C31;
		d.name = "CORE-3 raising consumer";
		VpSkeleton::AddConsume(d, VpSkeleton::kP4SourceStats, 0);
		return std::vector<VpSkeleton::ConsumerDecl>(1, d);
	}
}
