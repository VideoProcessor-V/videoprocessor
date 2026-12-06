// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// Load-time pairing check of the VP-V extension ABI (M2 P2, D-P2b).
//
// VP_LIBPLACEBO_PLUGIN_API_VERSION is Bill's number again, so it no longer tells a VP-V renderer DLL from a Bill
// DLL or from a VP-V DLL of another extension ABI. The loader (the executable's proxy and the DirectShow
// filter's plugin loader) therefore also requires the export VideoProcessorLibplaceboVpvAbi (VpvAbi.h) and
// that it returns kVpvExtensionAbi. A missing or different export refuses the plugin with a visible reason,
// the same path as an API mismatch ("Redeploy VideoProcessor.exe and the vprenderer folders together").
//
// Attach (below) is the second step: the DLL refuses to create renderers until a VP loader attached with the number.
// Check / Attach / CheckAndAttach are pure/header-only and do not log; CheckAndAttachModule performs the full
// build-ID + ABI + attach handshake, records per-flavor refusal status, and logs refusals visibly. C++14.

#include <VP-V/abi/VpvAbi.h>

#include <windows.h>

#include <string>

namespace Vpv
{
	namespace PluginGuard
	{
		static constexpr const char* kVpvBuildIdExport = "VideoProcessorLibplaceboGetBuildId";
		using VpvBuildIdFn = const char* (__cdecl*)();

		// The decision on the export function (null: the plugin has no such export). Pure; testable without a DLL.
		inline bool CheckAbiFunction(VpvAbiFn function, std::string& reason)
		{
			if (!function)
			{
				reason = "VP Renderer DLL refused: it lacks the VP-V extension ABI export (" +
					std::string(kVpvAbiExport) + "), so it is not from this build line. Redeploy "
					"VideoProcessor.exe and the vprenderer folders together from the same build.";
				return false;
			}
			const uint32_t actual = function();
			if (actual != kVpvExtensionAbi)
			{
				reason = "VP Renderer DLL refused: VP-V extension ABI " + std::to_string(actual) +
					", VideoProcessor.exe expects " + std::to_string(kVpvExtensionAbi) +
					". Redeploy VideoProcessor.exe and the vprenderer folders together from the same build.";
				return false;
			}
			reason.clear();
			return true;
		}

		// The attach step (after Check): the DLL builds no renderer for a host that has not attached with the
		// matching number. Pure decision on the export function; null = the plugin lacks it.
		inline bool AttachFunction(VpvAttachFn function, std::string& reason)
		{
			if (!function)
			{
				reason = "VP Renderer DLL refused: it lacks the VP-V attach export (" + std::string(kVpvAttachExport) +
					"). Redeploy VideoProcessor.exe and the vprenderer folders together from the same build.";
				return false;
			}
			if (!function(kVpvExtensionAbi))
			{
				reason = "VP Renderer DLL refused: it did not accept VP-V extension ABI " + std::to_string(kVpvExtensionAbi) +
					". Redeploy VideoProcessor.exe and the vprenderer folders together from the same build.";
				return false;
			}
			reason.clear();
			return true;
		}

		// Attaches the loaded plugin module; call it after Check succeeded, before any renderer is created.
		inline bool Attach(HMODULE module, std::string& reason)
		{
			const VpvAttachFn function = module ?
				reinterpret_cast<VpvAttachFn>(GetProcAddress(module, kVpvAttachExport)) : nullptr;
			return AttachFunction(function, reason);
		}

		// True when the loaded plugin module carries the matching extension ABI.
		inline bool Check(HMODULE module, std::string& reason)
		{
			const VpvAbiFn function = module ?
				reinterpret_cast<VpvAbiFn>(GetProcAddress(module, kVpvAbiExport)) : nullptr;
			return CheckAbiFunction(function, reason);
		}

		// The loaders' one call (S4A A5: one Bill line instead of two): Check, then Attach; `reason` names the first
		// step that refused. Same order, same reasons and same early exit as the two calls it replaces.
		inline bool CheckAndAttach(HMODULE module, std::string& reason)
		{
			return Check(module, reason) && Attach(module, reason);
		}

		// Full module pairing guard (VpvPluginGuard.cpp): verifies VpBuildIdentity::CheckPair,
		// extension ABI Check, and Attach handshake; records per-flavor refusal status and logs
		// any refusal visibly via DebugLog::Log. Does not unload `module`.
		bool CheckAndAttachModule(HMODULE module, bool beta, std::string& reason);

		// Loader entry used by LibplaceboPluginVideoRenderer.cpp: determines beta flavor from the
		// module export (or pluginPath fallback), runs CheckAndAttachModule(module, beta, reason),
		// and unloads `module` via FreeLibrary on refusal so no rejected DLL remains mapped.
		bool CheckAndAttachModule(HMODULE module, const wchar_t* pluginPath);

		// Per-flavor refusal status recorded by CheckAndAttachModule.
		bool IsRefused(bool beta = false);
		std::string LastRefusalReason(bool beta = false);

		// Binds a host-side proxy (or direct plugin renderer) to its inner DLL renderer and
		// module's VideoProcessorLibplaceboVpvQueryExtension export so Vpv::Query<T> resolves
		// extensions with zero virtual slots on Bill's IVideoRenderer. UnbindProxy MUST run
		// before destroying `inner` so no dangling pointer can ever be queried.
		void BindProxy(const IVideoRenderer* proxy, const IVideoRenderer* inner, HMODULE module);
		void UnbindProxy(const IVideoRenderer* proxy) noexcept;

		// Orderly process-exit helper (never from DllMain): invokes VideoProcessorLibplaceboShutdown
		// on every attached renderer plugin DLL still loaded so Lifecycle::Shutdown drains reapers
		// cleanly prior to DLL unload.
		void ShutdownAttachedPlugins() noexcept;
	}
}
