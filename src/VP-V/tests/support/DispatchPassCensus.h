// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
//
// Test-side pass census (CF-D red A): every shader a pl_dispatch RUNS is recorded by name through libplacebo's own dispatch
// callback (pl_dispatch_callback: run_pass calls it once per executed pass, with the pass's shader steps; a custom shader's
// description is one of its steps). Only the dispatch the census is attached to is seen: owner fills run on the skeleton GPU
// device's own dispatch (OwnerGpuDevice::OwnerDispatch), so a census on a reader's dispatch counts that reader's passes only.
#pragma once

#include <libplacebo/dispatch.h>

#include <string>
#include <vector>

namespace VpvTestSupport
{
	class PassCensus
	{
	public:
		explicit PassCensus(pl_dispatch dispatch) : dispatch_(dispatch)
		{
			if (dispatch_ != nullptr)
				pl_dispatch_callback(dispatch_, this, &PassCensus::OnPass);
		}
		~PassCensus()
		{
			if (dispatch_ != nullptr)
				pl_dispatch_callback(dispatch_, nullptr, nullptr);
		}
		PassCensus(const PassCensus&) = delete;
		PassCensus& operator=(const PassCensus&) = delete;

		// Passes run whose name (any step, or the joined description) contains `needle`.
		int Count(const std::string& needle) const
		{
			int n = 0;
			for (const std::string& name : names_)
				n += name.find(needle) != std::string::npos ? 1 : 0;
			return n;
		}
		int Total() const { return static_cast<int>(names_.size()); }
		void Clear() { names_.clear(); }
		const std::vector<std::string>& Names() const { return names_; }

		// The debander's PRIVATE grain split passes at 953515e85 (VpDebander.cpp): SplitLowBand's low band ("VideoProcessor deband:
		// grain split (half + across)" / "(down)" / "(half)" / "(across)") and the contour tensor prepass "VideoProcessor deband: grain
		// split (contours)". All five share this prefix; the main pass is "VideoProcessor deband, grain split" (a comma) and is not
		// matched. CF-D item 1 deletes all five.
		static const char* PrivateSplitPrefix() { return "VideoProcessor deband: grain split ("; }
		int PrivateSplitPasses() const { return Count(PrivateSplitPrefix()); }
		// The debander's main SPLIT pass (with or without the hold); counted as the census's liveness control.
		int MainSplitPasses() const { return Count("VideoProcessor deband, grain split"); }

		std::string Joined() const
		{
			std::string s;
			for (const std::string& name : names_)
				s += (s.empty() ? "" : " | ") + name;
			return s;
		}

	private:
		static void OnPass(void* priv, const struct pl_dispatch_info* info)
		{
			PassCensus* self = static_cast<PassCensus*>(priv);
			if (self == nullptr || info == nullptr || info->shader == nullptr)
				return;
			std::string name;
			for (int i = 0; i < info->shader->num_steps; ++i)
				if (info->shader->steps != nullptr && info->shader->steps[i] != nullptr)
					name += (name.empty() ? "" : " ; ") + std::string(info->shader->steps[i]);
			if (info->shader->description != nullptr)
				name += (name.empty() ? "" : " ; ") + std::string(info->shader->description);
			self->names_.push_back(name);
		}

		pl_dispatch dispatch_ = nullptr;
		std::vector<std::string> names_;
	};
}
