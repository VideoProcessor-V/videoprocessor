// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>

#include <algorithm>
#include <cstring>

namespace TdV2
{
	bool SkeletonTdProducts::AcquireBytes(VpSkeleton::ProductId id, uint64_t seq, std::vector<uint8_t>& out, size_t minBytes)
	{
		if (demand_ == nullptr || host_ == nullptr)
			return false;
		const Vpv::Skeleton::FrameMemo fm = demand_->MemoFor(host_, seq);
		if (!fm.Valid())
			return false;
		const VpSkeleton::AcquireResult r = fm.memo->Acquire(id, seq, VpSkeleton::AcquireForm::Cpu);
		if (!r.Ok() || r.cpu == nullptr || r.cpuBytes < minBytes)
			return false;
		out.assign(r.cpu, r.cpu + r.cpuBytes);
		return true;
	}

	bool SkeletonTdProducts::ReadP15(uint64_t seq, QualityPattern::Record& rec, bool& causal)
	{
		std::vector<uint8_t> bytes;
		causal = false;
		if (!AcquireBytes(VpSkeleton::kQualityPattern, seq, bytes, sizeof(QualityPattern::Record)))
		{
			causal = true;   // P15 is not in the graph (short queue): the causal P15c stands in, provisional by its own flag
			if (!AcquireBytes(VpSkeleton::kQualityPatternCausal, seq, bytes, sizeof(QualityPattern::Record)))
				return false;
		}
		std::memcpy(&rec, bytes.data(), sizeof(QualityPattern::Record));
		return true;
	}

	bool SkeletonTdProducts::ReadP16(uint64_t seq, VpUnit::CodingEvidence::SummaryEntry& entry)
	{
		return host_ != nullptr && VpUnit::CodingEvidence::SummaryRegistry::Instance().FindSeq(host_, seq, &entry);
	}

	bool SkeletonTdProducts::ReadFocus(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		return AcquireBytes(VpSkeleton::kFocusMap, seq, bytes, size_t(FocusMap::kBytesPerBlock));
	}

	bool SkeletonTdProducts::ReadFace(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		return AcquireBytes(VpSkeleton::kFaceMask, seq, bytes, FaceMask::kFixedBytes);
	}

	void TdHostConnection::PublishStatus()
	{
		std::lock_guard<std::mutex> lock(statusMutex_);
		if (statusShown_ != status_)
			statusShown_ = status_;
	}

	void TdHostConnection::Withdraw()
	{
		if (declaredHost_ == nullptr)
			return;
		if (Vpv::Skeleton::IExternalDemand* demand = demandInjected_ ? declaredDemand_ : Vpv::Skeleton::Demand())
			demand->ClearExternalDemand(declaredHost_, this);
		declaredHost_ = nullptr;
		declaredDemand_ = nullptr;
		faceDeclared_ = false;
		declaredErasures_ = 0;
	}

	void TdHostConnection::Release()
	{
		if (!active_.load() && declaredHost_ == nullptr)
			return;
		Withdraw();
		const bool wasActive = active_.exchange(false);
		mode_ = Mode::Off;
		input_ = TdHostFrameInput();
		snapshot_ = LiveTdProductSnapshot();
		standIns_.Reset();
		status_.clear();
		PublishStatus();
		if (wasActive)
			TdProducts::RemoveRequestingHost();
	}

	void TdHostConnection::EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted)
	{
		if (demand == nullptr || f.host == nullptr)
			return;
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand && faceDeclared_ == faceWanted && declaredErasures_ == erasures)
			return;
		if (declaredHost_ != nullptr)
			Withdraw();   // another renderer, another face state, or an erased entry: one entry per module, never a dangling owner
		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "temporal detail (shared products read path)";
		VpSkeleton::AddConsume(d, VpSkeleton::kQualityPattern, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kCodingEvidence, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kFocusMap, 0);
		if (faceWanted)
			VpSkeleton::AddConsume(d, VpSkeleton::kFaceMask, 0);
		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);
		consumers.push_back(CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail));
		const uint64_t before = demand->ExternalErasures(f.host);   // read BEFORE the declaration: an erase that races it moves the count
		demand->SetRaisingExternalDemand(f.host, this, consumers, std::vector<VpSkeleton::ProductId>(), std::string("temporal detail"));
		declaredHost_ = f.host;
		declaredDemand_ = demand;
		demandInjected_ = f.demand != nullptr;
		faceDeclared_ = faceWanted;
		declaredErasures_ = before;
		++declarations_;
	}

	void TdHostConnection::ReadProducts(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, const TdV2RuntimeSettings& rs)
	{
		using VpUnit::CodingEvidence::SummaryEntry;
		input_ = TdHostFrameInput();
		input_.seq = f.seq;
		input_.width = f.width;
		input_.height = f.height;
		input_.grid = TdCellGrid::ForFrame(f.width, f.height);
		SkeletonTdProducts own(demand, f.host);
		ITdSharedProducts* products = f.products != nullptr ? f.products : (demand != nullptr ? &own : nullptr);

		// P15: the one frame-role product (TD owns no detector).
		QualityPattern::Record rec;
		std::memset(&rec, 0, sizeof(rec));
		bool causal = false;
		const bool haveRec = products != nullptr && products->ReadP15(f.seq, rec, causal);
		const QualityPattern::View view = QualityPattern::Read(haveRec ? &rec : nullptr, causal);
		input_.role = FrameRoleInputFromView(view, &standIns_, haveRec ? &rec : nullptr);

		// P16: the per-frame CPU summary of N, N-1, N-2 (absent -> the named stand-in is engaged inside the source).
		SummaryEntry cur, prev1, prev2;
		const bool haveCur = products != nullptr && products->ReadP16(f.seq, cur);
		const bool havePrev1 = haveCur && f.seq >= 1u && products->ReadP16(f.seq - 1u, prev1);
		const bool havePrev2 = haveCur && f.seq >= 2u && products->ReadP16(f.seq - 2u, prev2);
		const SharedCodingGridSource grid(haveCur ? &cur : nullptr, havePrev1 ? &prev1 : nullptr, havePrev2 ? &prev2 : nullptr);
		input_.codingGrid = grid.Measure(nullptr, nullptr, nullptr, f.width, f.height, haveCur ? cur.sourceBits : 0, &standIns_);
		input_.hasStepPrior = false;

		// Focus map: focus-change cells = TD's existing hard veto (explicitFocusChangeCells); explicitDefocusedCells stays null (TD's bokehMode).
		std::vector<uint8_t> focusBytes;
		const bool haveFocus = products != nullptr && f.width > 0 && f.height > 0 && products->ReadFocus(f.seq, focusBytes);
		const FocusMap::Geometry geometry = FocusMap::Geometry::Make((std::max)(f.width, 0), (std::max)(f.height, 0));
		const FocusCellsResult focus = FocusCellsFrom(geometry, haveFocus ? focusBytes.data() : nullptr, haveFocus ? focusBytes.size() : 0,
			input_.grid, &standIns_);
		input_.hasFocus = focus.produced;
		input_.focusChange = focus.focusChange;

		// Face mask: read only while face_detect is on (the demand names it only then).
		std::vector<uint8_t> faceBytes;
		FaceMask::View faceView;
		if (faceWanted && products != nullptr && products->ReadFace(f.seq, faceBytes))
		{
			faceView.data = faceBytes.data();
			faceView.bytes = faceBytes.size();
			faceView.grid.width = f.width;
			faceView.grid.height = f.height;
		}
		const FaceMaskCellsResult face = FaceMaskCellsFrom(faceView, input_.grid, faceWanted, &standIns_);
		input_.hasFaceMask = face.produced;
		input_.faceMask = face.mask;

		LiveTdProductInputs in;
		in.settings = rs;
		in.originalPathway = false;
		in.timeUs = f.timeUs;
		in.codingEvidenceValid = haveCur && !cur.missing;
		in.qualityPatternValid = view.available && !causal;
		in.qualityPatternCausalValid = view.available && causal;
		in.wiredToLiveRenderer = true;
		snapshot_ = BuildLiveTdProductSnapshot(in);

		TdCtrlIStatusInput st;
		st.settings = rs;
		st.originalPathway = false;
		st.wiredToLiveRenderer = true;
		st.usableLeadE = 0;   // the read path asks for no look-ahead lead (aheadDepth 0)
		st.standIns = &standIns_;
		status_ = FormatTdCtrlIStatus(st);
		status_ += std::string(" | products: ") + QualityPattern::StatusText(view) + ", coding evidence: " +
			(in.codingEvidenceValid ? "available" : "absent") + ", " + focus.note + ", " + face.note;
		if (demand == nullptr)
		{
			status_ += " | no skeleton module: the shared products are unavailable";
		}
		else
		{
			const std::string producer = demand->QualityPatternStatusOf(f.host);
			if (!producer.empty())
				status_ += " | " + producer;
		}
	}

	void TdHostConnection::OnFrameLive(const Frame& f)
	{
		const TdV2RuntimeSettings rs = f.settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*f.settings) : TdV2RuntimeSettings();
		const Config config = BuildTdV2Config(rs, f.originalPathway);   // Original -> Mode::Off
		const TdDependencyActivation dep = ResolveTdDependencies(rs, f.originalPathway, true);
		if (f.settings == nullptr || config.mode == Mode::Off || !dep.enableAnalysisLane)
		{
			Release();   // off (or Original) after being on: withdraw the demand, clear the request, say nothing
			return;
		}
		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		const bool faceWanted = demand != nullptr && f.host != nullptr && demand->FaceMaskWantedOf(f.host);
		if (!active_.exchange(true))
			TdProducts::AddRequestingHost();   // once per activation; Release() takes it back
		mode_ = rs.mode;
		standIns_.Reset();
		EnsureDemand(f, demand, faceWanted);
		ReadProducts(f, demand, faceWanted, rs);
		PublishStatus();
	}
}
