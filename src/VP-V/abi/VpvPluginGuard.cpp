// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#include <pch.h>

#include <VP-V/abi/VpvPluginGuard.h>
#include <VP-V/abi/VpvPluginApi.h>
#include <VP-V/abi/VpvRendererAccess.h>
#include <VP-V/abi/VpBuildIdentity.h>

#include <DebugLog.h>

#include <cwctype>
#include <mutex>
#include <string>
#include <unordered_map>
#include <utility>

namespace Vpv
{
	namespace
	{
		struct ProxyBinding
		{
			const IVideoRenderer* inner = nullptr;
			VpvQueryExtensionFn queryExtension = nullptr;
		};

		struct ExtensionRegistry
		{
			std::mutex proxyMutex;
			std::unordered_map<const IVideoRenderer*, ProxyBinding> proxies;
			std::mutex providerMutex;
			std::unordered_map<const IVideoRenderer*, ExtensionProviderFn> providers;
		};

		ExtensionRegistry& GetExtensionRegistry()
		{
			static ExtensionRegistry registry;
			return registry;
		}
	}

	ScopedExtensionProvider::ScopedExtensionProvider(
		const IVideoRenderer* renderer,
		ExtensionProviderFn provider)
		: renderer_(renderer)
	{
		if (!renderer_)
			return;
		ExtensionRegistry& reg = GetExtensionRegistry();
		std::lock_guard<std::mutex> lock(reg.providerMutex);
		const auto it = reg.providers.find(renderer_);
		if (it != reg.providers.end())
		{
			hadPrevious_ = true;
			previous_ = std::move(it->second);
			it->second = std::move(provider);
		}
		else
		{
			reg.providers.emplace(renderer_, std::move(provider));
		}
	}

	ScopedExtensionProvider::~ScopedExtensionProvider() noexcept
	{
		if (!renderer_)
			return;
		try
		{
			ExtensionRegistry& reg = GetExtensionRegistry();
			std::lock_guard<std::mutex> lock(reg.providerMutex);
			if (hadPrevious_)
				reg.providers[renderer_] = std::move(previous_);
			else
				reg.providers.erase(renderer_);
		}
		catch (...)
		{
		}
	}

	void* QueryExtension(const IVideoRenderer* renderer, const char* iid) noexcept
	{
		if (!renderer || !iid)
			return nullptr;
		try
		{
			ExtensionRegistry& reg = GetExtensionRegistry();
			// 1. Scoped test/mock providers (copied under lock so callbacks may re-enter safely).
			ExtensionProviderFn provider;
			bool hasProvider = false;
			{
				std::lock_guard<std::mutex> lock(reg.providerMutex);
				const auto it = reg.providers.find(renderer);
				if (it != reg.providers.end())
				{
					provider = it->second;
					hasProvider = true;
				}
			}
			if (hasProvider)
				return provider ? provider(iid) : nullptr;

			// 2. Bound host proxies / DirectShow filter renderers. Holding proxyMutex across
			//    the leaf C export prevents UnbindProxy from returning while a query is in flight.
			{
				std::lock_guard<std::mutex> lock(reg.proxyMutex);
				const auto it = reg.proxies.find(renderer);
				if (it != reg.proxies.end())
				{
					return it->second.queryExtension
						? it->second.queryExtension(it->second.inner, iid)
						: nullptr;
				}
			}

			// 3. Direct DLL IVideoRenderer* (e.g. direct-DLL unit tests without a proxy):
			//    pin the DLL owning the renderer's vtable across the C export call.
			const void* const vtblAddr = *reinterpret_cast<const void* const*>(renderer);
			if (!vtblAddr)
				return nullptr;
			HMODULE ownerModule = nullptr;
			if (!::GetModuleHandleExW(
				GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
				reinterpret_cast<LPCWSTR>(vtblAddr),
				&ownerModule) || !ownerModule)
			{
				return nullptr;
			}
			struct ModulePinGuard
			{
				HMODULE module;
				~ModulePinGuard() noexcept
				{
					if (module)
						::FreeLibrary(module);
				}
			} moduleGuard{ ownerModule };
			const auto queryFn = reinterpret_cast<VpvQueryExtensionFn>(
				::GetProcAddress(ownerModule, kVpvQueryExtensionExport));
			return queryFn ? queryFn(renderer, iid) : nullptr;
		}
		catch (...)
		{
			return nullptr;
		}
	}

	namespace PluginGuard
	{
		namespace
		{
			std::mutex g_refusalMutex;
			bool g_refused[2] = { false, false };
			std::string g_refusalReason[2];
			HMODULE g_attachedModules[2] = { nullptr, nullptr };

			bool InferBetaFlavor(HMODULE module, const wchar_t* pluginPath)
			{
				using IsBetaFn = bool(__cdecl*)();
				const auto isBeta = module ?
					reinterpret_cast<IsBetaFn>(
						GetProcAddress(module, "VideoProcessorLibplaceboIsBeta")) :
					nullptr;
				if (isBeta)
				{
					try { return isBeta(); }
					catch (...) { return false; }
				}
				if (!pluginPath)
					return false;
				std::wstring lower(pluginPath);
				for (wchar_t& ch : lower)
					ch = static_cast<wchar_t>(std::towlower(ch));
				return lower.find(L"beta") != std::wstring::npos;
			}
		}

		bool CheckAndAttachModule(HMODULE module, bool beta, std::string& reason)
		{
			const auto getBuildId = module ?
				reinterpret_cast<VpvBuildIdFn>(GetProcAddress(module, kVpvBuildIdExport)) :
				nullptr;
			const char* pluginId = nullptr;
			if (getBuildId)
			{
				try { pluginId = getBuildId(); }
				catch (...) { pluginId = nullptr; }
			}

			bool ok = VpBuildIdentity::CheckPair(VpBuildIdentity::Id(), pluginId, reason);
			if (ok)
				ok = Check(module, reason) && Attach(module, reason);

			const size_t slot = beta ? 1u : 0u;
			{
				std::lock_guard<std::mutex> lock(g_refusalMutex);
				g_refused[slot] = !ok;
				g_refusalReason[slot] = ok ? std::string() : reason;
				if (ok && module)
					g_attachedModules[slot] = module;
			}

			if (!ok)
			{
				DebugLog::Log(
					"VP Renderer plugin refused (%s): %s",
					beta ? "beta" : "stable",
					reason.c_str());
			}
			return ok;
		}

		bool CheckAndAttachModule(HMODULE module, const wchar_t* pluginPath)
		{
			const bool beta = InferBetaFlavor(module, pluginPath);
			std::string reason;
			if (CheckAndAttachModule(module, beta, reason))
				return true;
			if (pluginPath && *pluginPath)
			{
				DebugLog::Log(
					"VP Renderer plugin refused: unloading path=%ls",
					pluginPath);
			}
			if (module)
				FreeLibrary(module);
			return false;
		}

		bool IsRefused(bool beta)
		{
			std::lock_guard<std::mutex> lock(g_refusalMutex);
			return g_refused[beta ? 1u : 0u];
		}

		std::string LastRefusalReason(bool beta)
		{
			std::lock_guard<std::mutex> lock(g_refusalMutex);
			return g_refusalReason[beta ? 1u : 0u];
		}

		void BindProxy(const IVideoRenderer* proxy, const IVideoRenderer* inner, HMODULE module)
		{
			if (!proxy)
				return;
			if (!inner || !module)
			{
				UnbindProxy(proxy);
				return;
			}
			const auto queryFn = reinterpret_cast<VpvQueryExtensionFn>(
				::GetProcAddress(module, kVpvQueryExtensionExport));
			if (!queryFn)
			{
				// VPV-FALLBACK vpv-plugin-proxy-bind
				DebugLog::Log("VP Renderer plugin proxy bind skipped: missing %s export",
					kVpvQueryExtensionExport);
				UnbindProxy(proxy);
				return;
			}
			ExtensionRegistry& reg = GetExtensionRegistry();
			std::lock_guard<std::mutex> lock(reg.proxyMutex);
			reg.proxies[proxy] = ProxyBinding{ inner, queryFn };
		}

		void UnbindProxy(const IVideoRenderer* proxy) noexcept
		{
			if (!proxy)
				return;
			try
			{
				ExtensionRegistry& reg = GetExtensionRegistry();
				std::lock_guard<std::mutex> lock(reg.proxyMutex);
				reg.proxies.erase(proxy);
			}
			catch (...)
			{
			}
		}

		void ShutdownAttachedPlugins() noexcept
		{
			try
			{
				HMODULE modules[2] = { nullptr, nullptr };
				{
					std::lock_guard<std::mutex> lock(g_refusalMutex);
					modules[0] = g_attachedModules[0];
					modules[1] = g_attachedModules[1];
					g_attachedModules[0] = nullptr;
					g_attachedModules[1] = nullptr;
				}
				for (size_t i = 0; i < 2; ++i)
				{
					HMODULE mod = modules[i];
					if (!mod || (i == 1 && mod == modules[0]))
						continue;
					HMODULE pinned = nullptr;
					if (!::GetModuleHandleExW(
						GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS,
						reinterpret_cast<LPCWSTR>(mod),
						&pinned) || pinned != mod)
					{
						if (pinned)
							::FreeLibrary(pinned);
						continue;
					}
					struct ModulePinGuard
					{
						HMODULE module;
						~ModulePinGuard() noexcept
						{
							if (module)
								::FreeLibrary(module);
						}
					} guard{ pinned };
					const auto shutdownFn = reinterpret_cast<VideoProcessorLibplaceboShutdownFn>(
						::GetProcAddress(pinned, VP_LIBPLACEBO_SHUTDOWN_EXPORT));
					if (shutdownFn)
						shutdownFn();
				}
			}
			catch (...)
			{
			}
		}
	}
}
