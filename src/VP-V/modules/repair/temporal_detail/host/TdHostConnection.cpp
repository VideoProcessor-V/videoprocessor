// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <VP-V/modules/repair/temporal_detail/host/TdHostConnection.h>

#include <VP-V/core/SkeletonAcquire.h>
#include <VP-V/modules/control/config/VpvTdV2Settings.h>
#include <VP-V/modules/motion/estimation/global_model/CameraProducts.h>
#include <VP-V/modules/motion/estimation/fast_objects/FastObjectOverlay.h>
#include <VP-V/modules/input/source_analysis/identity/quality_pattern/QualityPatternView.h>
#include <VP-V/modules/repair/temporal_detail/products/TdProductReads.h>
#include <VP-V/modules/repair/temporal_detail/v2/TdV2Scheduler.h>

#include <algorithm>
#include <cmath>
#include <cstring>

namespace TdV2
{
	namespace
	{
		// Recovers FaceMask's own grid from exact producer raster metadata when known, or from its payload header
		// (cellsW x cellsH at bytes 8..11) and exact payload length (kFixedBytes + cellsW * cellsH + softW * softH).
		// Rejects any recovered candidate smaller than (hintW, hintH) so truncated or smaller mismatched payloads fail closed.
		bool ResolveFaceGrid(const std::vector<uint8_t>& faceBytes, int exactW, int exactH, int hintW, int hintH,
			FaceMask::Grid& outGrid)
		{
			if (exactW > 0 && exactH > 0)
			{
				FaceMask::View exact;
				exact.data = faceBytes.data();
				exact.bytes = faceBytes.size();
				exact.grid.width = exactW;
				exact.grid.height = exactH;
				outGrid = exact.grid;
				return exact.Valid();
			}
			if (hintW > 0 && hintH > 0)
			{
				FaceMask::View direct;
				direct.data = faceBytes.data();
				direct.bytes = faceBytes.size();
				direct.grid.width = hintW;
				direct.grid.height = hintH;
				if (direct.Valid())
				{
					outGrid = direct.grid;
					return true;
				}
			}
			if (faceBytes.size() < FaceMask::kFixedBytes)
			{
				outGrid.width = hintW;
				outGrid.height = hintH;
				return false;
			}
			const uint8_t* p = faceBytes.data();
			const int cellsW = int(FaceMask::Get16(p + 8));
			const int cellsH = int(FaceMask::Get16(p + 10));
			if (FaceMask::Get32(p) == FaceMask::kMagic && FaceMask::Get16(p + 4) == FaceMask::kVersion
				&& p[6] == FaceMask::kCellPx && FaceMask::Get16(p + 12) <= FaceMask::kMaxFaces
				&& cellsW > 0 && cellsH > 0)
			{
				const size_t cellsBytes = size_t(cellsW) * size_t(cellsH);
				if (faceBytes.size() >= FaceMask::kFixedBytes + cellsBytes)
				{
					const size_t softBytes = faceBytes.size() - FaceMask::kFixedBytes - cellsBytes;
					for (int dw = 0; dw < 4; ++dw)
					{
						const int sw = cellsW * 4 - dw;
						if (sw <= 0 || (softBytes % size_t(sw)) != 0u)
							continue;
						const size_t sh = softBytes / size_t(sw);
						if (sh == 0u || sh > size_t(cellsH * 4))
							continue;
						const int dh = cellsH * 4 - int(sh);
						if (dh < 0 || dh >= 4)
							continue;
						const int candW = sw * FaceMask::kSoftPx;
						const int candH = int(sh) * FaceMask::kSoftPx;
						if ((hintW > 0 && candW < hintW) || (hintH > 0 && candH < hintH))
							continue;
						FaceMask::View cand;
						cand.data = p;
						cand.bytes = faceBytes.size();
						cand.grid.width = candW;
						cand.grid.height = candH;
						if (cand.Valid())
						{
							outGrid = cand.grid;
							return true;
						}
					}
				}
			}
			outGrid.width = hintW;
			outGrid.height = hintH;
			return false;
		}

		// Resolves kFocusMap's producer geometry from exact known source raster metadata (the producer's own
		// raster dims, explicit sourceWidth/Height, FaceMask's full-frame grid, or f.width x f.height).
		// Never invents a grid for a truncated or mismatched payload (preserves FocusMapK32 fail-closed).
		FocusMap::Geometry ResolveFocusGeometry(size_t focusBytes, int focusW, int focusH, int sourceW, int sourceH,
			const FaceMask::Grid* faceGrid, int cropW, int cropH)
		{
			const int candidates[4][2] = {
				{ focusW, focusH },
				{ sourceW, sourceH },
				{ faceGrid != nullptr ? faceGrid->width : 0, faceGrid != nullptr ? faceGrid->height : 0 },
				{ cropW, cropH }
			};
			for (int i = 0; i < 4; ++i)
			{
				const int cw = candidates[i][0];
				const int ch = candidates[i][1];
				if (cw <= 0 || ch <= 0)
					continue;
				const FocusMap::Geometry g = FocusMap::Geometry::Make(cw, ch);
				if (g.Blocks() * size_t(FocusMap::kBytesPerBlock) == focusBytes)
					return g;
			}
			return FocusMap::Geometry::Make((std::max)(cropW, 0), (std::max)(cropH, 0));
		}
	}

	bool SkeletonTdProducts::AcquireBytes(VpSkeleton::ProductId id, uint64_t seq, std::vector<uint8_t>& out, size_t minBytes,
		uint32_t* outWidth, uint32_t* outHeight)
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
		if (outWidth != nullptr)
			*outWidth = r.gpu.width;
		if (outHeight != nullptr)
			*outHeight = r.gpu.height;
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
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFocusMap, seq, bytes, size_t(FocusMap::kBytesPerBlock), &w, &h))
			return false;
		lastFocusSeq_ = seq;
		lastFocusW_ = static_cast<int>(w);
		lastFocusH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFocusRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFocusSeq_ != seq || lastFocusW_ <= 0 || lastFocusH_ <= 0)
			return false;
		width = lastFocusW_;
		height = lastFocusH_;
		return true;
	}

	bool SkeletonTdProducts::ReadFace(uint64_t seq, std::vector<uint8_t>& bytes)
	{
		uint32_t w = 0;
		uint32_t h = 0;
		if (!AcquireBytes(VpSkeleton::kFaceMask, seq, bytes, FaceMask::kFixedBytes, &w, &h))
			return false;
		lastFaceSeq_ = seq;
		lastFaceW_ = static_cast<int>(w);
		lastFaceH_ = static_cast<int>(h);
		return true;
	}

	bool SkeletonTdProducts::ReadFaceRaster(uint64_t seq, int& width, int& height)
	{
		if (lastFaceSeq_ != seq || lastFaceW_ <= 0 || lastFaceH_ <= 0)
			return false;
		width = lastFaceW_;
		height = lastFaceH_;
		return true;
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
		aheadDeclared_ = 0;
		declaredErasures_ = 0;
	}

	void TdHostConnection::Release()
	{
		if (!active_.load() && declaredHost_ == nullptr)
			return;
		Withdraw();
		const bool wasActive = active_.exchange(false);
		mode_ = Mode::Off;
		usableLeadE_ = 0;
		input_ = TdHostFrameInput();
		snapshot_ = LiveTdProductSnapshot();
		standIns_.Reset();
		status_.clear();
		PublishStatus();
		if (wasActive)
			TdProducts::RemoveRequestingHost();
	}

	void TdHostConnection::OnSettingsApplied(const VpvRenderer::Fields* settings, bool originalPathway)
	{
		if (!active_.load(std::memory_order_acquire) && declaredHost_ == nullptr)
			return;
		const TdV2RuntimeSettings rs = settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*settings) : TdV2RuntimeSettings();
		const Config config = BuildTdV2Config(rs, originalPathway);
		const TdDependencyActivation dep = ResolveTdDependencies(rs, originalPathway, true);
		if (settings == nullptr || config.mode == Mode::Off || !dep.enableAnalysisLane ||
			!ShouldProduceTdProducts(true, settings->latencyMode, rs.gamesMode))
			Release();
	}

	void TdHostConnection::EnsureDemand(const Frame& f, Vpv::Skeleton::IExternalDemand* demand, bool faceWanted, uint16_t requestedAhead)
	{
		if (demand == nullptr || f.host == nullptr)
			return;
		const uint64_t erasures = demand->ExternalErasures(f.host);
		if (declaredHost_ == f.host && declaredDemand_ == demand && faceDeclared_ == faceWanted &&
			aheadDeclared_ == requestedAhead && declaredErasures_ == erasures)
			return;
		if (declaredHost_ != nullptr)
			Withdraw();   // another renderer, another face/ahead state, or an erased entry: one entry per module, never a dangling owner
		VpSkeleton::ConsumerDecl d;
		d.id = kConsumerId;
		d.name = "temporal detail";
		d.aheadDepth = static_cast<uint8_t>((std::min<uint16_t>)(requestedAhead, VpSkeleton::kAheadCeiling));
		VpSkeleton::AddConsume(d, VpSkeleton::kQualityPattern, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kCodingEvidence, 0);
		VpSkeleton::AddConsume(d, VpSkeleton::kFocusMap, 0);
		if (faceWanted)
			VpSkeleton::AddConsume(d, VpSkeleton::kFaceMask, 0);
		std::vector<VpSkeleton::ConsumerDecl> consumers;
		consumers.push_back(d);
		consumers.push_back(CameraLink::DeclarationOf(CameraLink::CameraConsumer::TemporalDetail));
		const uint64_t before = demand->ExternalErasures(f.host);   // read BEFORE the declaration: an erase that races it moves the count
		demand->SetRaisingExternalDemandWithAhead(
			f.host, this, consumers, std::vector<VpSkeleton::ProductId>(),
			std::string("temporal detail"), requestedAhead, "temporal detail");
		declaredHost_ = f.host;
		declaredDemand_ = demand;
		demandInjected_ = f.demand != nullptr;
		faceDeclared_ = faceWanted;
		aheadDeclared_ = requestedAhead;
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

		// Face mask: read only while face_detect is on (the demand names it only then). Resolve its grid from the
		// payload header / length so cropped frames resample cleanly from the full delivered source raster.
		std::vector<uint8_t> faceBytes;
		FaceMask::View faceView;
		bool faceGridResolved = false;
		if (faceWanted && products != nullptr && products->ReadFace(f.seq, faceBytes))
		{
			faceView.data = faceBytes.data();
			faceView.bytes = faceBytes.size();
			int faceRasterW = 0;
			int faceRasterH = 0;
			(void)products->ReadFaceRaster(f.seq, faceRasterW, faceRasterH);
			const int exactW = faceRasterW > 0 ? faceRasterW : f.sourceWidth;
			const int exactH = faceRasterH > 0 ? faceRasterH : f.sourceHeight;
			faceGridResolved = ResolveFaceGrid(faceBytes, exactW, exactH, f.width, f.height, faceView.grid);
		}
		const FaceMaskCellsResult face = FaceMaskCellsFrom(faceView, input_.grid, faceWanted, &standIns_,
			f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
		input_.hasFaceMask = face.produced;
		input_.faceMask = face.mask;

		// Focus map: focus-change cells = TD's existing hard veto (explicitFocusChangeCells); explicitDefocusedCells stays null (TD's bokehMode).
		std::vector<uint8_t> focusBytes;
		const bool haveFocus = products != nullptr && f.width > 0 && f.height > 0 && products->ReadFocus(f.seq, focusBytes);
		int focusRasterW = 0;
		int focusRasterH = 0;
		if (haveFocus)
			(void)products->ReadFocusRaster(f.seq, focusRasterW, focusRasterH);
		const FocusMap::Geometry geometry = haveFocus
			? ResolveFocusGeometry(focusBytes.size(), focusRasterW, focusRasterH, f.sourceWidth, f.sourceHeight,
				faceGridResolved ? &faceView.grid : nullptr, f.width, f.height)
			: FocusMap::Geometry::Make((std::max)(f.width, 0), (std::max)(f.height, 0));
		const FocusCellsResult focus = FocusCellsFrom(geometry, haveFocus ? focusBytes.data() : nullptr, haveFocus ? focusBytes.size() : 0,
			input_.grid, &standIns_, f.cropOriginX, f.cropOriginY, f.width, f.height, f.sourceWidth, f.sourceHeight);
		input_.hasFocus = focus.produced;
		input_.focusChange = focus.focusChange;
		input_.inFocusConf = focus.inFocusConf;

		// Wave B: Fast Objects / Sports Ball protection mask (TD-36/TD-37; covers Valid/Predicted/Uncertain/Coasting, never Clutter).
		// Strictly requires exact frame match (Audit L1/L2), finite geometry, crop-origin alignment, and lazy allocation.
		size_t fastObjProtectedCells = 0;
		if (f.fastObjects != nullptr && f.fastObjects->hasFrame && f.fastObjects->count > 0u &&
			f.fastObjects->frameIndex == f.seq && input_.grid.Valid())
		{
			const float cropX = std::isfinite(f.cropOriginX) ? f.cropOriginX : 0.0f;
			const float cropY = std::isfinite(f.cropOriginY) ? f.cropOriginY : 0.0f;
			const float cellPxX = static_cast<float>(QualityPattern::kBlockGridCellEdge);
			const float cellPxY = static_cast<float>(QualityPattern::kBlockGridCellEdge);
			const float cellHalfDiag = 0.5f * std::hypot(cellPxX, cellPxY);
			const uint32_t trackCount = (std::min)(f.fastObjects->count, FastObjects::kMaxTracksHardCap);   // VPV-FALLBACK none: array bound (count never exceeds fixed capacity)
			CellMask foMask;
			for (uint32_t ti = 0; ti < trackCount; ++ti)
			{
				const FastObjects::FastObjectTrack& trk = f.fastObjects->tracks[ti];
				if (!FastObjects::IsProtectableTrack(trk))
					continue;
				if (!std::isfinite(trk.cx) || !std::isfinite(trk.cy) ||
					!std::isfinite(trk.radiusPx) || !std::isfinite(trk.posSigmaPx))
					continue;
				const bool hasCap = std::isfinite(trk.disocclusionCapsule.radiusPx) && trk.disocclusionCapsule.radiusPx > 0.0f &&
					std::isfinite(trk.disocclusionCapsule.x0) && std::isfinite(trk.disocclusionCapsule.y0) &&
					std::isfinite(trk.disocclusionCapsule.x1) && std::isfinite(trk.disocclusionCapsule.y1);
				if (trk.hasImpulse && (!std::isfinite(trk.impulseX) || !std::isfinite(trk.impulseY)))
					continue;
				if (foMask.cells.empty())
				{
					foMask.cellsW = input_.grid.cellsW;
					foMask.cellsH = input_.grid.cellsH;
					foMask.cells.assign(input_.grid.Cells(), uint8_t(0));
				}
				const float d = 2.0f + 3.0f * (std::max)(trk.posSigmaPx, 0.0f) + cellHalfDiag;
				const float r = (std::max)(trk.radiusPx, 1.0f);
				const float capR = hasCap ? (std::max)(trk.disocclusionCapsule.radiusPx, r) : r;
				float minX = trk.cx - r - d;
				float maxX = trk.cx + r + d;
				float minY = trk.cy - r - d;
				float maxY = trk.cy + r + d;
				if (hasCap)
				{
					minX = (std::min)(minX, (std::min)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) - capR - d);
					maxX = (std::max)(maxX, (std::max)(trk.disocclusionCapsule.x0, trk.disocclusionCapsule.x1) + capR + d);
					minY = (std::min)(minY, (std::min)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) - capR - d);
					maxY = (std::max)(maxY, (std::max)(trk.disocclusionCapsule.y0, trk.disocclusionCapsule.y1) + capR + d);
				}
				if (trk.hasImpulse)
				{
					minX = (std::min)(minX, trk.impulseX - capR - d);
					maxX = (std::max)(maxX, trk.impulseX + capR + d);
					minY = (std::min)(minY, trk.impulseY - capR - d);
					maxY = (std::max)(maxY, trk.impulseY + capR + d);
				}
				if (!trk.maskBox.Empty())
				{
					minX = (std::min)(minX, static_cast<float>(trk.maskBox.left) - d);
					maxX = (std::max)(maxX, static_cast<float>(trk.maskBox.right) + d);
					minY = (std::min)(minY, static_cast<float>(trk.maskBox.top) - d);
					maxY = (std::max)(maxY, static_cast<float>(trk.maskBox.bottom) + d);
				}
				// Translate full-frame source coordinates into delivered crop-relative TD cell grid.
				const int cx0 = (std::max)(0, static_cast<int>(std::floor((minX - cropX) / cellPxX)));
				const int cy0 = (std::max)(0, static_cast<int>(std::floor((minY - cropY) / cellPxY)));
				const int cx1 = (std::min)(input_.grid.cellsW - 1, static_cast<int>(std::floor((maxX - cropX) / cellPxX)));
				const int cy1 = (std::min)(input_.grid.cellsH - 1, static_cast<int>(std::floor((maxY - cropY) / cellPxY)));
				for (int cy = cy0; cy <= cy1; ++cy)
				{
					const float py = cropY + (static_cast<float>(cy) + 0.5f) * cellPxY;
					for (int cx = cx0; cx <= cx1; ++cx)
					{
						const size_t idx = static_cast<size_t>(cy) * static_cast<size_t>(input_.grid.cellsW) + static_cast<size_t>(cx);
						if (foMask.cells[idx] != 0u)
							continue;
						const float px = cropX + (static_cast<float>(cx) + 0.5f) * cellPxX;
						if (FastObjects::IsProtectedForTemporalDetail(*f.fastObjects, px, py, 2.0f + cellHalfDiag))
						{
							foMask.cells[idx] = 1u;
							++fastObjProtectedCells;
						}
					}
				}
			}
			if (fastObjProtectedCells > 0u)
			{
				input_.hasFastObjectMask = true;
				input_.fastObjectMask = std::move(foMask);
				standIns_.Engage(StandInKind::FastObjectMaskActive, "fast objects: protecting moving ball cells");
			}
		}

		LiveTdProductInputs in;
		in.settings = rs;
		in.originalPathway = false;
		in.timeUs = f.timeUs;
		in.codingEvidenceValid = haveCur && !cur.missing;
		in.qualityPatternValid = view.available && !causal;
		in.qualityPatternCausalValid = view.available && causal;
		in.wiredToLiveRenderer = true;
		snapshot_ = BuildLiveTdProductSnapshot(in);

		const bool effBackwardOnly = f.backwardOnly ||
			(f.settings != nullptr && f.settings->latencyMode == VpSkeleton::Admission::LatencyMode::Games);
		const int requestedAhead = effBackwardOnly ? 0 : ClampLookaheadFrames(rs.lookaheadFrames);
		int usableLead = 0;
		std::string boundBy;
		if (effBackwardOnly)
		{
			usableLead = 0;
			boundBy = "games mode (backward-only)";
		}
		else
		{
			const VpSkeleton::QueueWindowBoard* const board = f.windowBoard != nullptr
				? f.windowBoard
				: (demand != nullptr ? demand->WindowBoardOf(f.host) : nullptr);
			VpSkeleton::QueueWindow window;
			if (board != nullptr && board->Read(&window))
			{
				usableLead = (std::min)(requestedAhead, static_cast<int>(window.aheadCompute));
				if (usableLead < requestedAhead)
				{
					if (window.aheadBinding == VpSkeleton::AheadBinding::Budget)
						boundBy = "budget";
					else if (window.aheadBinding == VpSkeleton::AheadBinding::Ceiling)
						boundBy = "ceiling";
					else
						boundBy = "queue/budget";
				}
			}
			else
			{
				usableLead = 0;
				boundBy = "queue/budget";
			}
		}
		usableLeadE_ = usableLead;

		TdCtrlIStatusInput st;
		st.settings = rs;
		st.originalPathway = false;
		st.wiredToLiveRenderer = true;
		st.usableLeadE = usableLeadE_;
		st.aheadBoundBy = boundBy;
		st.standIns = &standIns_;
		status_ = FormatTdCtrlIStatus(st);
		status_ += std::string(" | products: ") + QualityPattern::StatusText(view) + ", coding evidence: " +
			(in.codingEvidenceValid ? "available" : "absent") + ", " + focus.note + ", " + face.note;
		if (fastObjProtectedCells > 0u)
			status_ += ", fast objects: " + std::to_string(fastObjProtectedCells) + " cells protected";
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
		TdV2RuntimeSettings rs = f.settings != nullptr ? VpvTdV2Settings::ToTdV2RuntimeSettings(*f.settings) : TdV2RuntimeSettings();
		if (f.lookaheadFrames != 0)
			rs.lookaheadFrames = ClampLookaheadFrames(f.lookaheadFrames);
		const Config config = BuildTdV2Config(rs, f.originalPathway);   // Original -> Mode::Off
		const TdDependencyActivation dep = ResolveTdDependencies(rs, f.originalPathway, true);
		if (f.settings == nullptr || config.mode == Mode::Off || !dep.enableAnalysisLane ||
			!ShouldProduceTdProducts(true, f.settings->latencyMode, rs.gamesMode))
		{
			Release();   // off, Original, or refused by low-latency mode: withdraw demand, clear request
			return;
		}
		Vpv::Skeleton::IExternalDemand* demand = f.demand != nullptr ? f.demand : Vpv::Skeleton::Demand();
		const bool faceWanted = demand != nullptr && f.host != nullptr && demand->FaceMaskWantedOf(f.host);
		if (!active_.exchange(true))
			TdProducts::AddRequestingHost();   // once per activation; Release() takes it back
		mode_ = rs.mode;
		standIns_.Reset();
		const bool effBackwardOnly = f.backwardOnly ||
			(f.settings->latencyMode == VpSkeleton::Admission::LatencyMode::Games);
		const uint16_t requestedAhead = effBackwardOnly ? 0u : static_cast<uint16_t>(rs.lookaheadFrames);
		EnsureDemand(f, demand, faceWanted, requestedAhead);
		ReadProducts(f, demand, faceWanted, rs);
		PublishStatus();
	}
}
