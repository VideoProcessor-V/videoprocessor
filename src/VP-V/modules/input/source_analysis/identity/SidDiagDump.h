// Copyright(C) 2026 VP-V contributors
// SPDX-License-Identifier: GPL-3.0-only
#pragma once

// SID diagnostic dump v4 (input.source_analysis (identity/); doc 100 s4 P0, E2): a DECISION-NEUTRAL, opt-in CSV writer for the classical
// detector (witness A, SourceResolutionMonitor) and the chain estimator (witness B, ChainEstimator). Gated by the environment variable
//   VP_SID_DUMP_V4_DIR = <absolute scratch directory>   (unset or empty = OFF: nothing is opened, nothing is written)
// read by the WRITER thread when it first writes and again whenever the owner's tag changes (SetDiagnosticTag). Each owner writes its own
// files <dir>\<tag>.<kind>.csv (truncated when opened): kinds a_frames / a_abr (the monitor), b_evals / b_sizes (the estimator); the
// column contract is in identity/README.md "Dump v4". Without a tag the files are named live<k> (k = a process-wide instance number).
// Writers only READ decision state (const accessors) and own their files; no decision, record, counter, log line or timing input of the
// detectors changes with the dump on or off (tests: ChainEvalRegistrationTests "DumpV4..."). Header-only, C++14, no Windows headers.
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fstream>
#include <functional>
#include <mutex>
#include <string>
#include <vector>
#ifdef _WIN32
#include <direct.h>
#include <io.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

namespace SourceIdentity
{
	namespace Diag
	{
		// The dump directory from the environment ("" = off).
		inline std::string DumpDirV4()
		{
			std::string dir;
#ifdef _MSC_VER
			char* v = nullptr;
			size_t len = 0;
			if (_dupenv_s(&v, &len, "VP_SID_DUMP_V4_DIR") == 0 && v != nullptr)
			{
				dir = v;
				std::free(v);
			}
#else
			const char* v = std::getenv("VP_SID_DUMP_V4_DIR");
			if (v != nullptr)
				dir = v;
#endif
			return dir;
		}

		// A process-wide instance number for owners without a tag.
		inline int NextInstance()
		{
			static std::atomic<int> next{ 0 };
			return next.fetch_add(1, std::memory_order_relaxed);
		}

		// "%.6g" (the number style of the cal dump); NaN / inf are written as they print.
		inline std::string Num(double v)
		{
			char b[48];
			std::snprintf(b, sizeof(b), "%.6g", v);
			return b;
		}

		// The owner's file-name tag (any thread sets it; the writer thread reads it when its generation moved).
		class Tag
		{
		public:
			void Set(const std::string& tag)
			{
				std::lock_guard<std::mutex> g(m_);
				tag_ = tag;
				gen_.fetch_add(1, std::memory_order_acq_rel);
			}
			uint64_t Gen() const { return gen_.load(std::memory_order_acquire); }
			// The tag and its generation, read together (a Set racing in between cannot split them).
			uint64_t Get(std::string& tag) const
			{
				std::lock_guard<std::mutex> g(m_);
				tag = tag_;
				return gen_.load(std::memory_order_acquire);
			}
			// One instance number per OWNER (all its files share it): the untagged file name live<k>.
			int Instance() const
			{
				int cur = instance_.load(std::memory_order_acquire);
				if (cur >= 0)
					return cur;
				const int mine = NextInstance();
				return instance_.compare_exchange_strong(cur, mine, std::memory_order_acq_rel) ? mine : cur;
			}

		private:
			mutable std::mutex m_;
			std::string tag_;
			std::atomic<uint64_t> gen_{ 0 };
			mutable std::atomic<int> instance_{ -1 };
		};

		// One CSV file of one kind. Writer thread only.
		class File
		{
		public:
			File() {}
			File(const File&) = delete;
			File& operator=(const File&) = delete;
			~File() { Close(); }

			// True when rows are to be written now (the dump is on for the current tag). Re-reads the environment and reopens the file only
			// when the tag's generation moved (or on the first call).
			bool Ready(const Tag& tag, const char* kind, const char* header)
			{
				if (!Pending(tag))
					return open_;
				std::string t;
				checked_ = true;
				seenGen_ = tag.Get(t);
				Close();
				const std::string dir = DumpDirV4();
				if (dir.empty())
					return false;
				if (t.empty())
					t = "live" + std::to_string(tag.Instance());
				for (char& c : t)
					if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
						c = '_';
				const char last = dir[dir.size() - 1];
				const std::string sep = (last == '\\' || last == '/') ? "" : "\\";
				f_.open((dir + sep + t + "." + kind + ".csv").c_str(), std::ios::out | std::ios::trunc);
				open_ = f_.is_open();
				if (open_)
					f_ << header << '\n';
				return open_;
			}

			// True when the next Ready() re-checks (first call, or the tag moved), i.e. when a row MAY be wanted; otherwise Ready() returns
			// the cached state. Lets a caller build a row's text (under its own lock) and write it later, outside the lock.
			bool Pending(const Tag& tag) const { return !checked_ || tag.Gen() != seenGen_; }
			bool MaybeOn(const Tag& tag) const { return open_ || Pending(tag); }

			std::ofstream& Out() { return f_; }

			// After each row: flushed every 64 rows (a partial run stays readable) and at Close.
			void EndRow()
			{
				if (++rows_ % 64 == 0)
					f_.flush();
			}

			uint64_t Rows() const { return rows_; }

			void Close()
			{
				if (f_.is_open())
				{
					f_.flush();
					f_.close();
				}
				open_ = false;
				rows_ = 0;
			}

		private:
			std::ofstream f_;
			bool open_ = false;
			bool checked_ = false;
			uint64_t seenGen_ = 0;
			uint64_t rows_ = 0;
		};

		// Column headers (the contract; identity/README.md "Dump v4" explains every column).
		inline const char* FramesHeaderV4()
		{
			return "seq,t_s,mode,coded_bits,output_bits,informative,informative_tiles,tiles,mixed,blank,black,cut,cuts,shots,ratio,ratio_h,ratio_v,coherence_h,coherence_v,"
				"trk_ratio,trk_cand,trk_ratio_h,trk_cand_h,trk_ratio_v,trk_cand_v,declared,conf,axis_ratio_x,axis_ratio_y,axis_conf,axis_conf_h,"
				"axis_conf_v,detail_above_raw,detail_above,chain_hold_mask,frame_quality,noise,apl,abr_events,abr_confounded,evidence_s";
		}
		inline const char* AbrHeaderV4()
		{
			return "type,report_seq,report_t_s,boundary_seq,boundary_t_s,direction,quality_step,ratio_step,confidence,on_grid,cut_confound,period_s";
		}
		inline const char* EvalsHeaderV4()
		{
			return "seq,t_s,shot_id,flags,cut,blank,fade,clear_window,menu_hold,abr_step,area_changed,window_cleared,step_codes,floor_codes,coded_bits,output_bits,"
				"classical_ok,classical_h,classical_v,safety,state_x,state_y,meas_n_x,meas_n_y,app_state_x,app_state_y,app_n_x,app_n_y,N_x,N_y,"
				"llr_x,llr_y,informative_x,informative_y,hold_x,hold_y,probe_seen_x,probe_seen_y,latched,latch_nx,latch_ny,latch_event,"
				"latch_confirmed,latch_deferred_now,latch_defer_cancelled,latch_held_back,clock_s,deferred,dwelling,defer_cause,defer_since_s,"
				"last_confirm_s,newest_credit_x_s,newest_credit_y_s,acc_x,acc_y,bar,c1,"
				"step_mark_state,step_mark_t0_s,step_mark_blocks,step_mark_confirmed,step_mark_cancelled,tentative_bucket_active,tentative_bucket_evals,tentative_bucket_voided,"
				"emp_floor_mode,floor_theoretical,emp_floor_x,emp_floor_y,emp_floor_valid_x,emp_floor_valid_y,emp_floor_fallback,null_calibrated,null_depth_class,"
				"cost_ms,floor_measured";
		}
		inline const char* SizesHeaderV4()
		{
			return "seq,t_s,shot_id,axis,N,n,geometry,parked,valid,stat,kernel,lines,credit_now,raw_now,newest_credit_s,llr_window,"
				"shot_open,shot_open_id,shot_open_newest_s,closed_shots,closed_sum,pending,shot_key,shot_start_s,shot_met";
		}

		// SID-44: local-only suspicious-clip saver with hard rolling size cap and explicit off switch.
		// Config key: source_id_save_suspicious_clips (default false = zero disk writes, zero allocations).
		// Writes real bundle files into localDir, deletes evicted oldest bundles from disk, rejects UNC/network paths
		// and path traversal, and logs the saved path + reason via logSink / LastLogLine(). Pure C++14, no Windows.h.
		struct SuspiciousClipSettings
		{
			bool enabled = false;
			uint64_t totalCapBytes = 256ULL * 1024ULL * 1024ULL;
			uint64_t maxBundleBytes = 16ULL * 1024ULL * 1024ULL;
			// Hard file-count cap so repeated small diagnostic summaries can never fill a folder with millions of files.
			size_t maxFiles = 256u;
			std::string localDir;
			std::function<void(const std::string&)> logSink;
		};

		struct SuspiciousClipEntry
		{
			std::string path;
			std::string reason;
			uint64_t bytes = 0;
		};

		class SuspiciousClipSaver
		{
		public:
			explicit SuspiciousClipSaver(const SuspiciousClipSettings& s = SuspiciousClipSettings()) : s_(s)
			{
				if (s_.enabled && !s_.localDir.empty() && !IsUncOrNetworkPath(s_.localDir))
				{
					const std::string cleanDir = NormalizeDir(s_.localDir);
					SeedFromDiskIfNeeded(cleanDir);
				}
			}

			void SetEnabled(bool on)
			{
				s_.enabled = on;
				if (s_.enabled && !s_.localDir.empty() && !IsUncOrNetworkPath(s_.localDir))
					SeedFromDiskIfNeeded(NormalizeDir(s_.localDir));
			}
			bool Enabled() const { return s_.enabled; }
			void SetLogSink(std::function<void(const std::string&)> sink) { s_.logSink = std::move(sink); }
			uint64_t TotalBytes() const { return totalBytes_; }
			uint64_t EvictedCount() const { return evictedCount_; }
			uint64_t SavedCount() const { return savedCount_; }
			size_t TrackedFileCount() const { return entries_.size(); }
			const std::string& LastSavedPath() const { return lastSavedPath_; }
			const std::string& LastLogLine() const { return lastLogLine_; }
			const std::string& LastError() const { return lastError_; }

			static bool IsOwnedBundleName(const std::string& name)
			{
				return IsSafeFileName(name) &&
					name.size() > 8u && // "sid_" (4) + at least 1 char + ".txt" (4)
					name.compare(0u, 4u, "sid_") == 0 &&
					EndsWith(name, ".txt");
			}

			static std::string BaseName(const std::string& path)
			{
				const size_t pos = path.find_last_of("\\/");
				return (pos == std::string::npos) ? path : path.substr(pos + 1u);
			}

			// Writes a real bundle file of `bytes` bytes strictly under localDir on this computer (never uploaded).
			// Rejects UNC/network paths (including mixed slashes) and filename traversal; writes to a temp file before
			// evicting oldest bundles so a write failure never destroys prior bundles; checks std::remove return codes;
			// seeds existing files from localDir so totalCapBytes holds across restarts.
			bool SaveBundle(const std::string& fileName, const std::string& reason, const void* payload, uint64_t bytes, std::string* pathOut = nullptr)
			{
				lastError_.clear();
				if (!s_.enabled)
					return false;
				if (s_.localDir.empty())
				{
					lastError_ = "localDir is empty";
					return false;
				}
				if (IsUncOrNetworkPath(s_.localDir))
				{
					lastError_ = "UNC/network localDir rejected";
					return false;
				}
				if (!IsOwnedBundleName(fileName))
				{
					lastError_ = "bundle filename must match sid_*.txt without path traversal";
					return false;
				}
				if (bytes == 0)
				{
					lastError_ = "bundle size is zero";
					return false;
				}
				if (bytes > s_.maxBundleBytes)
				{
					lastError_ = "bundle exceeds maxBundleBytes";
					return false;
				}
				if (bytes > s_.totalCapBytes)
				{
					lastError_ = "bundle exceeds totalCapBytes";
					return false;
				}
				if (s_.maxFiles == 0u)
				{
					lastError_ = "maxFiles limit is zero";
					return false;
				}

				const std::string cleanDir = NormalizeDir(s_.localDir);
				if (!EnsureLocalDir(cleanDir))
				{
					lastError_ = "failed to create local diagnostic directory";
					return false;
				}
				SeedFromDiskIfNeeded(cleanDir);

				const char last = cleanDir[cleanDir.size() - 1];
				const std::string sep = (last == '\\' || last == '/') ? "" : "\\";
				const std::string fullPath = cleanDir + sep + fileName;
				const std::string tempPath = fullPath + ".sidtmp";

				// Write to a staging temp file FIRST so a write error never destroys previously saved bundles.
				if (!WriteBundleFile(tempPath, reason, payload, bytes))
				{
					std::remove(tempPath.c_str());
					lastError_ = "failed to write staged diagnostic file: " + fileName;
					return false;
				}

				// Compute projected total and file count accounting for any existing entry at the exact same destination path.
				uint64_t existingSameBytes = 0;
				bool willAddNewEntry = true;
				for (size_t i = 0; i < entries_.size(); ++i)
				{
					if (entries_[i].path == fullPath)
					{
						existingSameBytes = entries_[i].bytes;
						willAddNewEntry = false;
						break;
					}
				}
				uint64_t projectedTotal = (totalBytes_ >= existingSameBytes ? totalBytes_ - existingSameBytes : 0ULL) + bytes;
				size_t projectedCount = entries_.size() + (willAddNewEntry ? 1u : 0u);

				// Evict oldest owned sid_*.txt bundles (excluding fullPath itself if overwriting) when byte or file cap is exceeded.
				while (projectedTotal > s_.totalCapBytes || projectedCount > s_.maxFiles)
				{
					size_t victimIdx = entries_.size();
					for (size_t i = 0; i < entries_.size(); ++i)
					{
						if (entries_[i].path != fullPath && IsOwnedBundleName(BaseName(entries_[i].path)))
						{
							victimIdx = i;
							break;
						}
					}
					if (victimIdx == entries_.size())
						break;
					const std::string victimPath = entries_[victimIdx].path;
					const std::string victimName = BaseName(victimPath);
					const uint64_t victimBytes = entries_[victimIdx].bytes;
					if (std::remove(victimPath.c_str()) != 0 && errno != ENOENT)
					{
						// Keep victim accounted in entries_ / totalBytes_ and abort cleanly without losing data.
						std::remove(tempPath.c_str());
						lastError_ = "failed to evict oldest diagnostic file: " + victimName;
						return false;
					}
					totalBytes_ = totalBytes_ >= victimBytes ? (totalBytes_ - victimBytes) : 0ULL;
					projectedTotal = projectedTotal >= victimBytes ? (projectedTotal - victimBytes) : 0ULL;
					if (projectedCount > 0u)
						--projectedCount;
					entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(victimIdx));
					++evictedCount_;
				}

				// If overwriting an existing bundle at fullPath, remove the old file before renaming staged tempPath.
				bool hadSameEntry = false;
				size_t sameIdx = entries_.size();
				for (size_t i = 0; i < entries_.size(); ++i)
				{
					if (entries_[i].path == fullPath)
					{
						hadSameEntry = true;
						sameIdx = i;
						break;
					}
				}
				if (hadSameEntry)
				{
					if (std::remove(fullPath.c_str()) != 0 && errno != ENOENT)
					{
						std::remove(tempPath.c_str());
						lastError_ = "failed to replace existing diagnostic file: " + fileName;
						return false;
					}
					totalBytes_ = totalBytes_ >= entries_[sameIdx].bytes ? (totalBytes_ - entries_[sameIdx].bytes) : 0ULL;
					entries_.erase(entries_.begin() + static_cast<std::ptrdiff_t>(sameIdx));
				}
				else
				{
					// Clear any untracked pre-existing file at fullPath so std::rename succeeds on Windows.
					if (std::remove(fullPath.c_str()) != 0 && errno != ENOENT)
					{
						std::remove(tempPath.c_str());
						lastError_ = "failed to clear destination diagnostic file: " + fileName;
						return false;
					}
				}

				if (std::rename(tempPath.c_str(), fullPath.c_str()) != 0)
				{
					std::remove(tempPath.c_str());
					lastError_ = "failed to commit staged diagnostic file: " + fileName;
					return false;
				}

				SuspiciousClipEntry e;
				e.path = fullPath;
				e.reason = reason;
				e.bytes = bytes;
				entries_.push_back(e);
				totalBytes_ += bytes;
				++savedCount_;
				lastSavedPath_ = fullPath;
				// Log basename only so user directories / Windows usernames never leak into logs.
				lastLogLine_ = "source_id_save_suspicious_clips: saved " + fileName + " (" + std::to_string(bytes) +
					" bytes, reason: " + reason + ")";
				if (s_.logSink)
					s_.logSink(lastLogLine_);
				if (pathOut != nullptr)
					*pathOut = fullPath;
				return true;
			}

			// Convenience overload writing a deterministic `bytes`-byte bundle file tagged with `reason`.
			bool SaveBundle(const std::string& fileName, const std::string& reason, uint64_t bytes, std::string* pathOut = nullptr)
			{
				return SaveBundle(fileName, reason, nullptr, bytes, pathOut);
			}

		private:
			static bool IsUncOrNetworkPath(const std::string& p)
			{
				return p.size() >= 2 && (p[0] == '\\' || p[0] == '/') && (p[1] == '\\' || p[1] == '/');
			}

			static std::string NormalizeDir(const std::string& raw)
			{
				std::string cleanDir = raw;
				while (cleanDir.size() > 1 && (cleanDir[cleanDir.size() - 1] == '\\' || cleanDir[cleanDir.size() - 1] == '/'))
				{
					if (cleanDir.size() == 3 && cleanDir[1] == ':')
						break;
					cleanDir.erase(cleanDir.size() - 1);
				}
				return cleanDir;
			}

			static bool EndsWith(const std::string& s, const char* suffix)
			{
				const size_t n = std::strlen(suffix);
				return s.size() >= n && s.compare(s.size() - n, n, suffix) == 0;
			}

			void SeedFromDiskIfNeeded(const std::string& cleanDir)
			{
				if (seeded_ && seededDir_ == cleanDir)
					return;
				seeded_ = true;
				seededDir_ = cleanDir;
				entries_.clear();
				totalBytes_ = 0;

				struct DiskItem
				{
					std::string name;
					std::string path;
					int64_t mtime = 0;
					uint64_t bytes = 0;
				};
				std::vector<DiskItem> found;
				const char last = cleanDir[cleanDir.size() - 1];
				const std::string sep = (last == '\\' || last == '/') ? "" : "\\";
#ifdef _WIN32
				const std::string pattern = cleanDir + sep + "sid_*.txt";
				struct __finddata64_t fd;
				const intptr_t h = _findfirst64(pattern.c_str(), &fd);
				if (h != -1)
				{
					do
					{
						if ((fd.attrib & _A_SUBDIR) != 0)
							continue;
						const std::string nm(fd.name);
						if (!IsOwnedBundleName(nm) || EndsWith(nm, ".sidtmp"))
							continue;
						DiskItem item;
						item.name = nm;
						item.path = cleanDir + sep + nm;
						item.mtime = static_cast<int64_t>(fd.time_write);
						item.bytes = fd.size > 0 ? static_cast<uint64_t>(fd.size) : 0ULL;
						found.push_back(item);
					} while (_findnext64(h, &fd) == 0);
					_findclose(h);
				}
#else
				DIR* d = opendir(cleanDir.c_str());
				if (d != nullptr)
				{
					struct dirent* ent = nullptr;
					while ((ent = readdir(d)) != nullptr)
					{
						const std::string nm(ent->d_name);
						if (!IsOwnedBundleName(nm) || EndsWith(nm, ".sidtmp"))
							continue;
						const std::string full = cleanDir + sep + nm;
						struct stat st;
						if (stat(full.c_str(), &st) == 0 && S_ISREG(st.st_mode))
						{
							DiskItem item;
							item.name = nm;
							item.path = full;
							item.mtime = static_cast<int64_t>(st.st_mtime);
							item.bytes = st.st_size > 0 ? static_cast<uint64_t>(st.st_size) : 0ULL;
							found.push_back(item);
						}
					}
					closedir(d);
				}
#endif
				std::sort(found.begin(), found.end(), [](const DiskItem& a, const DiskItem& b) {
					if (a.mtime != b.mtime)
						return a.mtime < b.mtime;
					return a.name < b.name;
				});
				for (size_t i = 0; i < found.size(); ++i)
				{
					SuspiciousClipEntry e;
					e.path = found[i].path;
					e.reason = "pre-existing";
					e.bytes = found[i].bytes;
					entries_.push_back(e);
					totalBytes_ += e.bytes;
				}
			}

			static bool IsSafeFileName(const std::string& name)
			{
				if (name.empty() || name == "." || name == "..")
					return false;
				if (name.find("..") != std::string::npos)
					return false;
				for (size_t i = 0; i < name.size(); ++i)
				{
					const char c = name[i];
					if (c == '\\' || c == '/' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' || c == '>' || c == '|')
						return false;
				}
				return true;
			}

			static bool MakeOneDir(const std::string& dir)
			{
#ifdef _WIN32
				if (_mkdir(dir.c_str()) == 0 || errno == EEXIST)
					return true;
#else
				if (mkdir(dir.c_str(), 0755) == 0 || errno == EEXIST)
					return true;
#endif
				return false;
			}

			static bool EnsureLocalDir(const std::string& dir)
			{
				if (dir.empty())
					return false;
				for (size_t i = 0; i < dir.size(); ++i)
				{
					if ((dir[i] == '\\' || dir[i] == '/') && i > 0)
					{
						if (i == 2 && dir[1] == ':')
							continue;
						const std::string prefix = dir.substr(0, i);
						if (!MakeOneDir(prefix))
							return false;
					}
				}
				if (dir.size() == 3 && dir[1] == ':' && (dir[2] == '\\' || dir[2] == '/'))
					return true;
				return MakeOneDir(dir);
			}

			static bool WriteBundleFile(const std::string& fullPath, const std::string& reason, const void* payload, uint64_t bytes)
			{
				std::ofstream f(fullPath.c_str(), std::ios::out | std::ios::binary | std::ios::trunc);
				if (!f.is_open())
					return false;
				if (payload != nullptr)
				{
					const char* ptr = static_cast<const char*>(payload);
					uint64_t rem = bytes;
					while (rem > 0 && f.good())
					{
						const uint64_t chunk = rem > 65536ULL ? 65536ULL : rem;
						f.write(ptr, static_cast<std::streamsize>(chunk));
						ptr += chunk;
						rem -= chunk;
					}
				}
				else
				{
					const std::string header = "SID-CLIP-V1 reason=" + reason + "\n";
					const uint64_t hdrBytes = header.size() < bytes ? static_cast<uint64_t>(header.size()) : bytes;
					if (hdrBytes > 0)
						f.write(header.data(), static_cast<std::streamsize>(hdrBytes));
					uint64_t rem = bytes - hdrBytes;
					char zeros[4096];
					std::memset(zeros, 0, sizeof(zeros));
					while (rem > 0 && f.good())
					{
						const uint64_t chunk = rem > sizeof(zeros) ? sizeof(zeros) : rem;
						f.write(zeros, static_cast<std::streamsize>(chunk));
						rem -= chunk;
					}
				}
				f.flush();
				const bool ok = f.good();
				f.close();
				return ok;
			}

			SuspiciousClipSettings s_;
			std::vector<SuspiciousClipEntry> entries_;
			uint64_t totalBytes_ = 0;
			uint64_t evictedCount_ = 0;
			uint64_t savedCount_ = 0;
			bool seeded_ = false;
			std::string seededDir_;
			std::string lastSavedPath_;
			std::string lastLogLine_;
			std::string lastError_;
		};
	}
}
