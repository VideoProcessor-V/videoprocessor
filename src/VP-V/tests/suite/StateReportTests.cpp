#include "pch.h"
#include "CppUnitTest.h"

#include <ConfigFile.h>
#include <VP-V/modules/control/diagnostics/DiagnosticHistory.h>
#include <VP-V/modules/control/diagnostics/StateReport.h>
#include <VP-V/modules/control/diagnostics/StateReportSettings.h>
#include <VP-V/modules/control/diagnostics/StoreZipWriter.h>
#include <VP-V/tests/support/UniqueTempPath.h>

#include <algorithm>
#include <cctype>
#include <fstream>
#include <set>
#include <sstream>
#include <string>
#include <vector>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;

// Report-a-problem bundle (owner 2026-10-17): the store-only ZIP, the report
// writer, redaction, retention, the auto-report limiter and the settings.
namespace
{
	std::wstring Widen(const std::string& text)
	{
		return std::wstring(text.begin(), text.end());
	}

	// A fresh, process- and call-unique folder under %TEMP% with RAII recursive cleanup.
	VpvTestSupport::ScopedTempDir TempFolder(const char* name)
	{
		const std::string prefix = std::string("vp-state-report-") + name;
		return VpvTestSupport::ScopedTempDir(prefix.c_str());
	}

	std::string ParentOf(const std::string& folder)
	{
		const size_t slash = folder.find_last_of("\\/");
		return (slash != std::string::npos) ? folder.substr(0, slash) : folder;
	}

	void WriteFileText(const std::string& path, const std::string& text)
	{
		std::ofstream out(path, std::ios::binary);
		out.write(text.data(), static_cast<std::streamsize>(text.size()));
	}

	std::vector<unsigned char> ReadBytes(const std::wstring& path)
	{
		std::ifstream in(std::string(path.begin(), path.end()), std::ios::binary);
		std::stringstream text;
		text << in.rdbuf();
		const std::string data = text.str();
		return std::vector<unsigned char>(data.begin(), data.end());
	}

	bool Contains(const std::string& text, const std::string& part)
	{
		return text.find(part) != std::string::npos;
	}

	const StoreZipWriter::ReadEntry* Find(const std::vector<StoreZipWriter::ReadEntry>& entries,
		const std::string& name)
	{
		for (const auto& entry : entries)
			if (entry.name == name)
				return &entry;
		return nullptr;
	}

	SYSTEMTIME MakeTime(WORD year, WORD month, WORD day, WORD hour, WORD minute, WORD second, WORD ms)
	{
		SYSTEMTIME time = {};
		time.wYear = year;
		time.wMonth = month;
		time.wDay = day;
		time.wHour = hour;
		time.wMinute = minute;
		time.wSecond = second;
		time.wMilliseconds = ms;
		return time;
	}

	StateReport::RedactionContext TestContext()
	{
		StateReport::RedactionContext context;
		context.keptRoots.emplace_back("C:\\Videoprocessor\\vp", "<vp>");
		context.keptRoots.emplace_back("C:\\Windows", "<windows>");
		context.words.emplace_back("victor", "<user>");
		context.words.emplace_back("CINEMA-PC", "<host>");
		return context;
	}

	std::string Redact(const std::string& text)
	{
		return StateReport::Redact(text, TestContext());
	}

	std::vector<unsigned char> Bytes(const std::string& text)
	{
		return std::vector<unsigned char>(text.begin(), text.end());
	}

	// Writes `text` to a temp .cfg and loads it fresh.
	bool LoadConfig(ConfigFile& config, const std::string& folder, const std::string& text)
	{
		const std::string path = folder + "\\settings.cfg";
		WriteFileText(path, text);
		return config.Load(path, ConfigFile::ReadPolicy::Fresh);
	}
}

namespace VideoProcessorTest
{
	TEST_CLASS(StoreZipWriterTests)
	{
	public:
		TEST_METHOD(RoundTripsEntriesByteExact)
		{
			std::string binary;
			for (int value = 0; value < 256; ++value)
				binary.push_back(static_cast<char>(value));
			StoreZipWriter zip(StoreZipWriter::MakeDosTime(2026, 10, 17, 21, 30, 45));
			Assert::IsTrue(zip.Add("empty.txt", "", 0));
			Assert::IsTrue(zip.Add("binary.bin", binary));
			Assert::IsTrue(zip.Add("config/VideoProcessor.cfg", std::string("[a]\nb: c\n")));
			Assert::AreEqual(static_cast<size_t>(3), zip.EntryCount());
			const std::vector<unsigned char> archive = zip.Finish();

			std::vector<StoreZipWriter::ReadEntry> entries;
			std::string error;
			Assert::IsTrue(StoreZipWriter::Read(archive, entries, &error), Widen(error).c_str());
			Assert::AreEqual(static_cast<size_t>(3), entries.size());
			Assert::AreEqual("empty.txt", entries[0].name.c_str());
			Assert::IsTrue(entries[0].data.empty());
			Assert::AreEqual("binary.bin", entries[1].name.c_str());
			Assert::IsTrue(entries[1].data == binary, L"all 256 byte values survive");
			Assert::AreEqual("config/VideoProcessor.cfg", entries[2].name.c_str());
			Assert::AreEqual("[a]\nb: c\n", entries[2].data.c_str());
		}

		TEST_METHOD(KnownCrc32)
		{
			Assert::AreEqual(static_cast<uint32_t>(0xCBF43926u), StoreZipWriter::Crc32("123456789", 9));
			Assert::AreEqual(static_cast<uint32_t>(0), StoreZipWriter::Crc32("", 0));
		}

		TEST_METHOD(InvalidAndDuplicateNamesAreRejected)
		{
			StoreZipWriter zip;
			const char* const invalid[] = { "", "/x", "a\\b", "../x", "a//b", "C:x", "a/../b", "a/", "./x" };
			for (const char* name : invalid)
				Assert::IsFalse(zip.Add(name, std::string("x")), Widen(name).c_str());
			Assert::AreEqual(static_cast<size_t>(0), zip.EntryCount());
			Assert::IsTrue(zip.Add("a/b.txt", std::string("x")));
			Assert::IsFalse(zip.Add("a/b.txt", std::string("y")), L"duplicate");
			Assert::AreEqual(static_cast<size_t>(1), zip.EntryCount());
			zip.Finish();
			Assert::IsFalse(zip.Add("late.txt", std::string("z")), L"after Finish");
		}

		TEST_METHOD(CorruptedDataFailsTheCrcCheck)
		{
			StoreZipWriter zip;
			Assert::IsTrue(zip.Add("a.txt", std::string("hello world")));
			std::vector<unsigned char> archive = zip.Finish();
			std::vector<StoreZipWriter::ReadEntry> entries;
			Assert::IsTrue(StoreZipWriter::Read(archive, entries));
			// The data follows the 30-byte local header and the name.
			archive[30 + 5 + 3] ^= 0x01;
			std::string error;
			Assert::IsFalse(StoreZipWriter::Read(archive, entries, &error));
			Assert::AreEqual("crc", error.c_str());

			std::vector<unsigned char> truncated(archive.begin(), archive.begin() + 10);
			Assert::IsFalse(StoreZipWriter::Read(truncated, entries));
		}
	};

	TEST_CLASS(StateReportTests)
	{
	public:
		TEST_METHOD(Sha256KnownVector)
		{
			Assert::AreEqual("ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad",
				StateReport::Sha256Hex("abc", 3).c_str());
			Assert::AreEqual("e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855",
				StateReport::Sha256Hex("", 0).c_str());
		}

		TEST_METHOD(FileNameFormat)
		{
			Assert::AreEqual("vp-report-20261017-213045-123.zip",
				StateReport::FileName(MakeTime(2026, 10, 17, 21, 30, 45, 123)).c_str());
			Assert::AreEqual("vp-report-20260105-010203-007.zip",
				StateReport::FileName(MakeTime(2026, 1, 5, 1, 2, 3, 7)).c_str());
		}

		TEST_METHOD(RetentionRemovesExactlyTheOldestByName)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("retention");
			const std::string& folder = tempDir.path;
			for (int i = 0; i < 25; ++i)
			{
				char name[64];
				std::snprintf(name, sizeof(name), "\\vp-report-20261017-1200%02d-000.zip", i);
				WriteFileText(folder + name, "x");
			}
			WriteFileText(folder + "\\other.zip", "x");
			WriteFileText(folder + "\\vp-report-x.zip.partial", "x");

			const std::vector<std::wstring> removed = StateReport::ApplyRetention(Widen(folder), 20);
			Assert::AreEqual(static_cast<size_t>(5), removed.size());
			for (int i = 0; i < 25; ++i)
			{
				char name[64];
				std::snprintf(name, sizeof(name), "\\vp-report-20261017-1200%02d-000.zip", i);
				const bool exists = GetFileAttributesA((folder + name).c_str()) != INVALID_FILE_ATTRIBUTES;
				Assert::AreEqual(i >= 5, exists, Widen(name).c_str());
			}
			Assert::IsTrue(GetFileAttributesA((folder + "\\other.zip").c_str()) != INVALID_FILE_ATTRIBUTES);
			Assert::IsTrue(GetFileAttributesA((folder + "\\vp-report-x.zip.partial").c_str()) != INVALID_FILE_ATTRIBUTES);
			Assert::AreEqual(static_cast<size_t>(20), StateReport::ListReports(Widen(folder)).size());
			Assert::IsTrue(StateReport::ApplyRetention(Widen(folder), 20).empty(), L"nothing more to remove");
		}

		TEST_METHOD(WriteProducesTheDocumentedBundle)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("write");
			const std::string& folder = tempDir.path;
			const std::string vp = folder + "\\vp";
			CreateDirectoryA(vp.c_str(), nullptr);
			WriteFileText(folder + "\\a.bin", "binary A");
			WriteFileText(folder + "\\b.dll", "binary B");
			WriteFileText(vp + "\\VideoProcessor.cfg",
				"[general]\n# comment kept\nqueue_size: 48\npassword: hunter2\napi_key = Zq9secretKey\n"
				"media = " + folder + "\\..\\Videos\\Film.mkv\nlog = " + vp + "\\logs\\vp.log\n");

			StateReport::Inputs inputs;
			inputs.vpRoot = Widen(vp);
			inputs.reportsDirectory = Widen(vp + "\\logs\\reports");
			inputs.trigger = "test";
			inputs.buildId = "0123456789abcdef0123456789abcdef";
			inputs.commit = "9f8e7d6";
			inputs.version = "1.4.02";
			inputs.pluginApi = 7;
			inputs.rendererName = "VP Renderer";
			inputs.binaries.push_back({ "VideoProcessor.exe", Widen(folder + "\\a.bin") });
			inputs.binaries.push_back({ "vprenderer\\VideoProcessorVPRenderer.dll", Widen(folder + "\\b.dll") });
			inputs.historyExe = "{\"src\":\"exe\",\"ring\":\"decision\"}\n{\"src\":\"exe\",\"ring\":\"stats\"}\n";
			inputs.historyRenderer = "{\"src\":\"renderer\",\"ring\":\"frame\"}\n";
			inputs.rendererContributed = true;
			inputs.logExcerpt = "12:00:00 opened " + folder + "\\..\\Videos\\Film.mkv for victor on CINEMA-PC\n";
			inputs.crashStateLive = "renderer: VP Renderer\nrefresh 23.976 Hz\n";
			inputs.liveSettings.push_back({ "profile", "film" });
			inputs.liveSettings.push_back({ "file", "D:\\Media\\x.mkv" });
			inputs.configFiles.push_back(Widen(vp + "\\VideoProcessor.cfg"));
			inputs.systemJson = "{}";
			inputs.thumbnailEnabled = false;
			inputs.keep = 20;
			inputs.localTime = MakeTime(2026, 10, 17, 21, 30, 45, 123);
			inputs.redaction.keptRoots.emplace_back(vp, "<vp>");
			inputs.redaction.keptRoots.emplace_back("C:\\Windows", "<windows>");
			inputs.redaction.words.emplace_back("victor", "<user>");
			inputs.redaction.words.emplace_back("CINEMA-PC", "<host>");

			const StateReport::Result result = StateReport::Write(inputs);
			Assert::IsTrue(result.ok, Widen(result.error).c_str());
			Assert::AreEqual("vp-report-20261017-213045-123.zip", result.fileName.c_str());
			Assert::IsTrue(GetFileAttributesW(result.path.c_str()) != INVALID_FILE_ATTRIBUTES);
			Assert::IsTrue(GetFileAttributesW((result.path + L".partial").c_str()) == INVALID_FILE_ATTRIBUTES,
				L"no leftover temporary file");

			std::vector<StoreZipWriter::ReadEntry> entries;
			std::string error;
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(result.path), entries, &error), Widen(error).c_str());
			const char* const expected[] = { "README.md", "manifest.json", "state-history.jsonl",
				"log-excerpt.txt", "crash-state.txt", "live-settings.json", "config/VideoProcessor.cfg",
				"system.json" };
			for (const char* name : expected)
				Assert::IsNotNull(Find(entries, name), Widen(name).c_str());
			Assert::IsNull(Find(entries, "thumbnail.png"), L"no thumbnail when switched off");
			Assert::IsNull(Find(entries, "thumbnail-missing.txt"));
			Assert::AreEqual(sizeof(expected) / sizeof(expected[0]), result.entries.size());

			// README names every file and every stats field.
			const std::string& readme = Find(entries, "README.md")->data;
			const char* const documented[] = { "manifest.json", "state-history.jsonl", "log-excerpt.txt",
				"crash-state.txt", "crash-state-last.txt", "live-settings.json", "config/", "system.json",
				"thumbnail.png" };
			for (const char* name : documented)
				Assert::IsTrue(Contains(readme, name), Widen(std::string("README lacks ") + name).c_str());
			const char* const* stats = DiagnosticHistory::StatsFieldNames();
			for (size_t field = 0; field < DiagnosticHistory::kStatsFields; ++field)
				Assert::IsTrue(Contains(readme, stats[field]),
					Widen(std::string("README lacks stats field ") + stats[field]).c_str());

			// Manifest.
			const std::string& manifest = Find(entries, "manifest.json")->data;
			Assert::IsTrue(Contains(manifest, "\"format_version\": 1"));
			Assert::IsTrue(Contains(manifest, "\"build_id\": \"0123456789abcdef0123456789abcdef\""));
			Assert::IsTrue(Contains(manifest, "\"plugin_api\": 7"));
			Assert::IsTrue(Contains(manifest, "\"commit\": \"9f8e7d6\""));
			Assert::IsTrue(Contains(manifest, "\"trigger\": \"test\""));
			Assert::IsTrue(Contains(manifest, "\"created_local\": \"2026-10-17T21:30:45.123\""));
			Assert::IsTrue(Contains(manifest, "\"history_rows\": {\"exe\": 2, \"renderer\": 1}"));
			uint64_t bytes = 0;
			const std::string hashA = StateReport::Sha256File(Widen(folder + "\\a.bin"), &bytes);
			Assert::AreEqual(static_cast<uint64_t>(8), bytes);
			Assert::AreEqual(StateReport::Sha256Hex("binary A", 8).c_str(), hashA.c_str());
			const std::string hashB = StateReport::Sha256File(Widen(folder + "\\b.dll"));
			Assert::IsTrue(Contains(manifest, "\"sha256\": \"" + hashA + "\""));
			Assert::IsTrue(Contains(manifest, "\"sha256\": \"" + hashB + "\""));
			Assert::IsTrue(Contains(manifest, "VideoProcessor.exe"));
			Assert::IsTrue(Contains(manifest, "VideoProcessorVPRenderer.dll"));
			Assert::IsTrue(Contains(manifest, "\"contents\": [\"README.md\", \"manifest.json\", \"state-history.jsonl\""));
			Assert::IsTrue(Contains(manifest, "\"config/VideoProcessor.cfg\""));
			Assert::IsTrue(Contains(manifest, "\"system.json\""));

			// History: both modules, in order.
			Assert::AreEqual("{\"src\":\"exe\",\"ring\":\"decision\"}\n{\"src\":\"exe\",\"ring\":\"stats\"}\n"
				"{\"src\":\"renderer\",\"ring\":\"frame\"}\n", Find(entries, "state-history.jsonl")->data.c_str());

			// Nothing personal or secret in any entry.
			const std::string parent = ParentOf(folder);
			for (const auto& entry : entries)
			{
				Assert::IsFalse(Contains(entry.data, parent), Widen("temp path in " + entry.name).c_str());
				Assert::IsFalse(Contains(entry.data, "\\Users\\"), Widen("Users in " + entry.name).c_str());
				Assert::IsFalse(Contains(entry.data, "hunter2"), Widen("secret in " + entry.name).c_str());
				Assert::IsFalse(Contains(entry.data, "Zq9secretKey"), Widen("secret in " + entry.name).c_str());
				Assert::IsFalse(Contains(entry.data, "CINEMA-PC"), Widen("host in " + entry.name).c_str());
				Assert::IsFalse(Contains(entry.data, "victor"), Widen("user in " + entry.name).c_str());
			}
			const std::string& config = Find(entries, "config/VideoProcessor.cfg")->data;
			Assert::IsTrue(Contains(config, "# comment kept"));
			Assert::IsTrue(Contains(config, "queue_size: 48"));
			Assert::IsTrue(Contains(config, "password: <redacted>"));
			Assert::IsTrue(Contains(config, "<vp>\\logs\\vp.log"));
			Assert::IsTrue(Contains(config, "media = <path>"));
			const std::string& log = Find(entries, "log-excerpt.txt")->data;
			Assert::IsTrue(Contains(log, "<path>"));
			Assert::IsTrue(Contains(log, "<user>") && Contains(log, "<host>"));
			Assert::IsTrue(Contains(Find(entries, "live-settings.json")->data, "\"profile\": \"film\""));
			Assert::IsFalse(Contains(Find(entries, "live-settings.json")->data, "D:\\Media"));
		}

		TEST_METHOD(ThumbnailSwitch)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("thumbnail");
			const std::string& folder = tempDir.path;
			StateReport::Inputs inputs;
			inputs.vpRoot = Widen(folder);
			inputs.reportsDirectory = Widen(folder + "\\reports");
			inputs.trigger = "test";
			inputs.systemJson = "{}";
			inputs.localTime = MakeTime(2026, 10, 17, 21, 30, 45, 1);
			inputs.redaction = TestContext();

			std::string png = "\x89PNG\r\n\x1a\n";
			png.push_back('\0');
			png += "pixels";
			inputs.thumbnailEnabled = true;
			inputs.thumbnailPng = Bytes(png);
			StateReport::Result result = StateReport::Write(inputs);
			Assert::IsTrue(result.ok, Widen(result.error).c_str());
			std::vector<StoreZipWriter::ReadEntry> entries;
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(result.path), entries));
			const auto* thumbnail = Find(entries, "thumbnail.png");
			Assert::IsNotNull(thumbnail);
			Assert::IsTrue(thumbnail->data == png, L"thumbnail byte-exact");
			Assert::IsNull(Find(entries, "thumbnail-missing.txt"));
			Assert::IsTrue(Contains(Find(entries, "manifest.json")->data, "\"thumbnail\": true"));

			inputs.thumbnailPng.clear();
			inputs.thumbnailNote = "VP Renderer not active";
			inputs.localTime = MakeTime(2026, 10, 17, 21, 30, 46, 1);
			result = StateReport::Write(inputs);
			Assert::IsTrue(result.ok, Widen(result.error).c_str());
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(result.path), entries));
			Assert::IsNull(Find(entries, "thumbnail.png"));
			const auto* missing = Find(entries, "thumbnail-missing.txt");
			Assert::IsNotNull(missing);
			Assert::IsTrue(Contains(missing->data, "VP Renderer not active"));
		}

		TEST_METHOD(WriteAppliesRetentionIncludingTheNewReport)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("write-retention");
			const std::string& folder = tempDir.path;
			const std::string reports = folder + "\\reports";
			CreateDirectoryA(reports.c_str(), nullptr);
			for (int i = 0; i < 20; ++i)
			{
				char name[64];
				std::snprintf(name, sizeof(name), "\\vp-report-20260101-0000%02d-000.zip", i);
				WriteFileText(reports + name, "old");
			}
			StateReport::Inputs inputs;
			inputs.vpRoot = Widen(folder);
			inputs.reportsDirectory = Widen(reports);
			inputs.trigger = "test";
			inputs.systemJson = "{}";
			inputs.keep = 20;
			inputs.localTime = MakeTime(2026, 10, 17, 21, 30, 45, 1);
			inputs.redaction = TestContext();
			const StateReport::Result result = StateReport::Write(inputs);
			Assert::IsTrue(result.ok, Widen(result.error).c_str());
			Assert::AreEqual(static_cast<size_t>(1), result.removed.size());
			const std::vector<std::wstring> left = StateReport::ListReports(Widen(reports));
			Assert::AreEqual(static_cast<size_t>(20), left.size());
			Assert::IsTrue(std::find(left.begin(), left.end(), Widen(result.fileName)) != left.end(),
				L"the new report is kept");
			Assert::IsTrue(GetFileAttributesA((reports + "\\vp-report-20260101-000000-000.zip").c_str()) ==
				INVALID_FILE_ATTRIBUTES, L"the oldest was removed");
		}

		TEST_METHOD(RedactionRemovesPathsAndKeepsVpFolder)
		{
			const std::string text = Redact("log=C:\\Users\\victor\\Videos\\My Film.mkv opened");
			Assert::IsFalse(Contains(text, "Users"), Widen(text).c_str());
			Assert::IsFalse(Contains(text, "victor"), Widen(text).c_str());
			Assert::IsFalse(Contains(text, "My Film"), Widen(text).c_str());
			Assert::IsTrue(Contains(text, "<path>"), Widen(text).c_str());
			Assert::IsTrue(Contains(text, " opened"), Widen(text).c_str());

			Assert::AreEqual("<vp>\\logs\\vp.log", Redact("C:\\Videoprocessor\\vp\\logs\\vp.log").c_str());
			const std::string forward = Redact("c:/videoprocessor/vp/luts/a.cube");
			Assert::IsTrue(forward.compare(0, 4, "<vp>") == 0, Widen(forward).c_str());
			Assert::AreEqual("<path>", Redact("D:\\Media\\x.mkv").c_str());
			Assert::AreEqual("<path>", Redact("\\\\server\\share\\x").c_str());
			Assert::AreEqual("<path>", Redact("E:/a b/c.txt").c_str());
			Assert::AreEqual("<windows>\\System32\\nvapi64.dll",
				Redact("C:\\Windows\\System32\\nvapi64.dll").c_str());
		}

		// S5 / F75: dotted filenames with spaces must redact through the LAST extension
		// instead of truncating at an internal dot like ".IV".
		TEST_METHOD(Batch1b_S5_RedactPathUsesLastExtensionForDottedFilenames)
		{
			const std::string bare = Redact("C:\\Films\\Ep.IV A New Hope.mkv");
			Assert::AreEqual("<path>", bare.c_str(), Widen(bare).c_str());
			Assert::IsFalse(Contains(bare, "Ep.IV"), Widen(bare).c_str());
			Assert::IsFalse(Contains(bare, "A New Hope"), Widen(bare).c_str());
			Assert::IsFalse(Contains(bare, ".mkv"), Widen(bare).c_str());

			const std::string inProse = Redact("opened C:\\Films\\Ep.IV A New Hope.mkv cleanly");
			Assert::AreEqual("opened <path> cleanly", inProse.c_str(), Widen(inProse).c_str());
			Assert::IsFalse(Contains(inProse, "A New Hope"), Widen(inProse).c_str());

			// Negative control: ordinary dotted prose without a path is preserved verbatim.
			const char* const prose = "refresh 23.976 Hz and build 1.4.02 ready";
			Assert::AreEqual(prose, Redact(prose).c_str());
		}

		TEST_METHOD(RedactionRemovesSecretValues)
		{
			const char* const lines[] = { "password: hunter2", "api_key = abc123", "api_key\t=\ttabsecret",
				"#token: xyz", "  \"secret\": \"s3\"", "serial: 1234", "url: http://x.y/z" };
			const char* const secrets[] = { "hunter2", "abc123", "tabsecret", "xyz", "s3", "1234", "x.y" };
			for (size_t i = 0; i < sizeof(lines) / sizeof(lines[0]); ++i)
			{
				const std::string text = Redact(lines[i]);
				Assert::IsTrue(Contains(text, "<redacted>"), Widen(text).c_str());
				Assert::IsFalse(Contains(text, secrets[i]), Widen(text).c_str());
			}

			// Escaped quotes inside JSON strings and non-string JSON secret values stay valid JSON.
			const std::string escapedQuote = Redact("{\"password\": \"ab\\\"cd\", \"session\": 1, \"serial\": 12345}");
			Assert::AreEqual("{\"password\": \"<redacted>\", \"session\": \"<redacted>\", \"serial\": \"<redacted>\"}",
				escapedQuote.c_str());

			// JSON-escaped UNC paths and kept roots.
			const std::string jsonUnc = Redact(R"({"unc": "\\\\server\\share\\file.mkv"})");
			Assert::IsFalse(Contains(jsonUnc, "server"), Widen(jsonUnc).c_str());
			Assert::IsFalse(Contains(jsonUnc, "share"), Widen(jsonUnc).c_str());
			Assert::AreEqual(R"({"unc": "<path>"})", jsonUnc.c_str());

			const std::string jsonKept = Redact(R"({"log": "C:\\Videoprocessor\\vp\\logs\\vp.log"})");
			Assert::AreEqual(R"({"log": "<vp>\\logs\\vp.log"})", jsonKept.c_str());
		}

		TEST_METHOD(RedactionReplacesEmailUrlUserAndHost)
		{
			Assert::AreEqual("contact <email> now", Redact("contact victor@example.com now").c_str());
			Assert::AreEqual("see <url>", Redact("see https://example.com/a?b").c_str());
			Assert::AreEqual("user <user> here", Redact("user Victor here").c_str());
			const std::string host = Redact("machine cinema-pc ready");
			Assert::IsFalse(Contains(host, "cinema-pc"), Widen(host).c_str());
			Assert::IsTrue(Contains(host, "<host>"), Widen(host).c_str());
		}

		TEST_METHOD(RedactionLeavesOrdinaryLinesAlone)
		{
			const char* const lines[] = { "queue_size: 48", "shortcut: Ctrl+Alt+D", "refresh 23.976 Hz",
				"Ratio 16:9", "time 12:34:56.789", "driver 31.0.15.3667", "a:b", "[shortcuts]" };
			for (const char* line : lines)
				Assert::AreEqual(line, Redact(line).c_str());
		}

		TEST_METHOD(SecretKeyClassification)
		{
			const char* const secret[] = { "password", "Api_Key", "TOKEN", "serial_number" };
			for (const char* key : secret)
				Assert::IsTrue(StateReport::IsSecretKey(key), Widen(key).c_str());
			const char* const plain[] = { "queue_size", "shortcut", "state_report", "auto_report",
				"report_thumbnail" };
			for (const char* key : plain)
				Assert::IsFalse(StateReport::IsSecretKey(key), Widen(key).c_str());
		}

		TEST_METHOD(AutoReportLimiterRateLimits)
		{
			StateReport::AutoReportLimiter limiter(600000, 5);
			Assert::AreEqual(0, limiter.Count());
			Assert::IsTrue(limiter.Allow(1000));
			Assert::IsFalse(limiter.Allow(2000));
			Assert::IsFalse(limiter.Allow(600999));
			Assert::IsTrue(limiter.Allow(601000));
			Assert::AreEqual(2, limiter.Count());
			int allowed = 2;
			uint64_t now = 601000;
			for (int i = 0; i < 20; ++i)
			{
				now += 10ull * 60 * 60 * 1000;
				if (limiter.Allow(now))
					++allowed;
			}
			Assert::AreEqual(5, allowed, L"at most five per run");
			Assert::AreEqual(5, limiter.Count());
		}

		// Bug hunt 3 (SH11): an automatic report refused because one is being
		// saved spends no slot of the limiter.
		TEST_METHOD(AutoReportLimiterBusySpendsNoSlot)
		{
			StateReport::AutoReportLimiter limiter(600000, 5);
			Assert::IsFalse(limiter.Allow(1000, true), L"busy: not written");
			Assert::AreEqual(0, limiter.Count(), L"busy: no slot spent");
			Assert::IsTrue(limiter.Allow(1500), L"the next trigger still writes at once");
			Assert::AreEqual(1, limiter.Count());
			for (int i = 0; i < 10; ++i)
				Assert::IsFalse(limiter.Allow(700000 + i, true));
			Assert::AreEqual(1, limiter.Count());
		}

		// Bug hunt 3 (SH11): a write that never finished leaves a .partial;
		// retention removes it once it is stale (a younger one may be a write in
		// progress, perhaps another instance's).
		TEST_METHOD(RetentionRemovesStalePartialWrites)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("partial");
			const std::string& folder = tempDir.path;
			WriteFileText(folder + "\\vp-report-20261017-120000-000.zip.partial", "x");
			WriteFileText(folder + "\\vp-report-20261017-130000-000.zip.partial", "y");
			// Age the first one by ten minutes.
			{
				struct ScopedHandle
				{
					HANDLE h = INVALID_HANDLE_VALUE;
					explicit ScopedHandle(HANDLE handle) : h(handle) {}
					~ScopedHandle()
					{
						if (h != INVALID_HANDLE_VALUE && h != nullptr)
							CloseHandle(h);
					}
					ScopedHandle(const ScopedHandle&) = delete;
					ScopedHandle& operator=(const ScopedHandle&) = delete;
				};
				const std::string stalePath = folder + "\\vp-report-20261017-120000-000.zip.partial";
				ScopedHandle file(CreateFileA(stalePath.c_str(), FILE_WRITE_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE,
					nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
				Assert::IsTrue(file.h != INVALID_HANDLE_VALUE);
				FILETIME now = {};
				GetSystemTimeAsFileTime(&now);
				ULARGE_INTEGER old;
				old.LowPart = now.dwLowDateTime;
				old.HighPart = now.dwHighDateTime;
				old.QuadPart -= 10ull * 60 * 10000000ull;
				FILETIME aged = { old.LowPart, old.HighPart };
				Assert::IsTrue(SetFileTime(file.h, nullptr, nullptr, &aged) != FALSE);
			}
			const std::vector<std::wstring> removed = StateReport::ApplyRetention(Widen(folder), 20);
			Assert::AreEqual(static_cast<size_t>(1), removed.size());
			Assert::IsTrue(GetFileAttributesA((folder + "\\vp-report-20261017-120000-000.zip.partial").c_str()) ==
				INVALID_FILE_ATTRIBUTES, L"the stale partial write is removed");
			Assert::IsTrue(GetFileAttributesA((folder + "\\vp-report-20261017-130000-000.zip.partial").c_str()) !=
				INVALID_FILE_ATTRIBUTES, L"a fresh one (a write in progress) stays");
		}

		TEST_METHOD(CollectSystemJsonHasNoIdentity)
		{
			const std::string json = StateReport::CollectSystemJson();
			Assert::IsTrue(json.compare(0, 1, "{") == 0);
			Assert::IsTrue(Contains(json, "\"os\""));
			Assert::IsTrue(Contains(json, "\"gpus\""));
			Assert::IsTrue(Contains(json, "\"displays\""));
			char computer[MAX_COMPUTERNAME_LENGTH + 1] = {};
			DWORD size = sizeof(computer);
			if (GetComputerNameA(computer, &size) && size >= 3)
				Assert::IsFalse(Contains(json, computer), L"computer name");
			char user[256] = {};
			size = sizeof(user);
			if (GetUserNameA(user, &size) && size > 3)
				Assert::IsFalse(Contains(json, user), L"user name");
		}

		// Opus 5.5 seal-audit item L-3 regression: when inputs.configFiles contains two distinct
		// directories that each hold a vpv.cfg with different content (e.g. main_dir\vpv.cfg and
		// renderer_dir\vpv.cfg), StateReport::Write must succeed with two distinct non-colliding
		// config/ ZIP entries preserving both redacted contents intact.
		TEST_METHOD(OpusL3DistinctDirectoriesVpvCfgProduceUniqueZipEntries)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("dup-vpv-cfg");
			const std::string& root = tempDir.path;
			const std::string mainDir = root + "\\main_dir";
			const std::string rendererDir = root + "\\renderer_dir";
			Assert::IsTrue(CreateDirectoryA(mainDir.c_str(), nullptr) != FALSE);
			Assert::IsTrue(CreateDirectoryA(rendererDir.c_str(), nullptr) != FALSE);

			const std::string hostCfg = mainDir + "\\VideoProcessor.cfg";
			const std::string mainVpv = mainDir + "\\vpv.cfg";
			const std::string rendererVpv = rendererDir + "\\vpv.cfg";
			WriteFileText(hostCfg, "[general]\nrenderer: VP Renderer\n");
			WriteFileText(mainVpv,
				"[vpv]\npipeline_original_pathway: off\n"
				"[ambient]\nport: COM3\npassword: main_secret_111\n");
			WriteFileText(rendererVpv,
				"[vpv]\npipeline_original_pathway: on\n"
				"[ambient]\nport: COM9\napi_key: renderer_secret_222\n");

			StateReport::Inputs inputs;
			inputs.vpRoot = Widen(root);
			inputs.reportsDirectory = Widen(root + "\\reports");
			inputs.trigger = "test";
			inputs.systemJson = "{}";
			inputs.localTime = MakeTime(2026, 12, 3, 7, 30, 0, 1);
			inputs.redaction = TestContext();
			inputs.configFiles.push_back(Widen(hostCfg));
			inputs.configFiles.push_back(Widen(mainVpv));
			inputs.configFiles.push_back(Widen(rendererVpv));

			const StateReport::Result result = StateReport::Write(inputs);
			Assert::IsTrue(result.ok, Widen(result.error).c_str());

			std::vector<StoreZipWriter::ReadEntry> entries;
			std::string error;
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(result.path), entries, &error), Widen(error).c_str());

			// Verify zero duplicate ZIP entry names (case-insensitively).
			std::set<std::string> seenLower;
			std::vector<const StoreZipWriter::ReadEntry*> vpvEntries;
			for (const auto& entry : entries)
			{
				std::string lower = entry.name;
				std::transform(lower.begin(), lower.end(), lower.begin(),
					[](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
				Assert::IsTrue(seenLower.insert(lower).second,
					Widen("L-3: duplicate ZIP entry name: " + entry.name).c_str());
				if (entry.name.compare(0, 7, "config/") == 0 && entry.name != "config/VideoProcessor.cfg")
					vpvEntries.push_back(&entry);
			}

			const auto* hostEntry = Find(entries, "config/VideoProcessor.cfg");
			Assert::IsNotNull(hostEntry, L"L-3: config/VideoProcessor.cfg must be archived");
			Assert::IsTrue(Contains(hostEntry->data, "renderer: VP Renderer"));

			Assert::AreEqual(static_cast<size_t>(2), vpvEntries.size(),
				L"L-3: two distinct vpv.cfg files must produce two distinct config/ ZIP entries");
			Assert::AreNotEqual(vpvEntries[0]->name, vpvEntries[1]->name,
				L"L-3: the two vpv.cfg ZIP entries must have distinct names");
			Assert::IsNotNull(Find(entries, "config/vpv.cfg"),
				L"L-3: first vpv.cfg keeps config/vpv.cfg");
			for (const auto* e : vpvEntries)
			{
				Assert::IsTrue(e->name.size() > 11 && e->name.compare(0, 10, "config/vpv") == 0 &&
					e->name.compare(e->name.size() - 4, 4, ".cfg") == 0,
					Widen("L-3: disambiguated entry must preserve config/vpv*.cfg shape: " + e->name).c_str());
			}

			bool foundMainContent = false;
			bool foundRendererContent = false;
			for (const auto* e : vpvEntries)
			{
				Assert::IsFalse(Contains(e->data, "main_secret_111"), L"L-3: main secret must be redacted");
				Assert::IsFalse(Contains(e->data, "renderer_secret_222"), L"L-3: renderer secret must be redacted");
				Assert::IsTrue(Contains(e->data, "<redacted>"), L"L-3: redacted marker must be present");
				if (Contains(e->data, "port: COM3") && Contains(e->data, "pipeline_original_pathway: off"))
					foundMainContent = true;
				if (Contains(e->data, "port: COM9") && Contains(e->data, "pipeline_original_pathway: on"))
					foundRendererContent = true;
			}
			Assert::IsTrue(foundMainContent, L"L-3: main_dir\\vpv.cfg content must be preserved intact");
			Assert::IsTrue(foundRendererContent, L"L-3: renderer_dir\\vpv.cfg content must be preserved intact");

			const auto* manifest = Find(entries, "manifest.json");
			Assert::IsNotNull(manifest);
			Assert::IsTrue(Contains(manifest->data, "\"" + vpvEntries[0]->name + "\""));
			Assert::IsTrue(Contains(manifest->data, "\"" + vpvEntries[1]->name + "\""));

			// Negative control 1 (Rule 3): prove the archive collision hazard is real — adding two
			// identical config/vpv.cfg names directly to StoreZipWriter without disambiguation fails.
			StoreZipWriter rawZip;
			Assert::IsTrue(rawZip.Add("config/vpv.cfg", std::string("[vpv]\npipeline_original_pathway: off\n")));
			Assert::IsFalse(rawZip.Add("config/vpv.cfg", std::string("[vpv]\npipeline_original_pathway: on\n")),
				L"L-3 negative control: raw StoreZipWriter must reject colliding config/vpv.cfg");

			// Negative control 2: a missing second vpv.cfg must not create a phantom disambiguated entry.
			StateReport::Inputs singleInputs = inputs;
			singleInputs.localTime = MakeTime(2026, 12, 3, 7, 30, 1, 1);
			singleInputs.configFiles.clear();
			singleInputs.configFiles.push_back(Widen(mainVpv));
			singleInputs.configFiles.push_back(Widen(root + "\\nonexistent_dir\\vpv.cfg"));
			const StateReport::Result singleRes = StateReport::Write(singleInputs);
			Assert::IsTrue(singleRes.ok, Widen(singleRes.error).c_str());
			std::vector<StoreZipWriter::ReadEntry> singleEntries;
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(singleRes.path), singleEntries, &error), Widen(error).c_str());
			size_t singleVpvCount = 0;
			for (const auto& entry : singleEntries)
				if (entry.name.compare(0, 7, "config/") == 0)
					++singleVpvCount;
			Assert::AreEqual(static_cast<size_t>(1), singleVpvCount,
				L"L-3 negative control: absent second vpv.cfg must yield exactly one config/ entry");

			// Edge-case disambiguation: case-only collision (vpv.cfg vs VPV.CFG in distinct dirs)
			// and extensionless filename collision (customcfg in distinct dirs -> config/customcfg
			// and config/customcfg_2) must produce unique case-insensitive ZIP entries with intact contents.
			const std::string caseDirA = root + "\\case_a";
			const std::string caseDirB = root + "\\case_b";
			const std::string extDirA = root + "\\extless_a";
			const std::string extDirB = root + "\\extless_b";
			Assert::IsTrue(CreateDirectoryA(caseDirA.c_str(), nullptr) != FALSE);
			Assert::IsTrue(CreateDirectoryA(caseDirB.c_str(), nullptr) != FALSE);
			Assert::IsTrue(CreateDirectoryA(extDirA.c_str(), nullptr) != FALSE);
			Assert::IsTrue(CreateDirectoryA(extDirB.c_str(), nullptr) != FALSE);

			const std::string caseLowerVpv = caseDirA + "\\vpv.cfg";
			const std::string caseUpperVpv = caseDirB + "\\VPV.CFG";
			const std::string extlessFirst = extDirA + "\\customcfg";
			const std::string extlessSecond = extDirB + "\\customcfg";
			WriteFileText(caseLowerVpv,
				"[vpv]\npipeline_original_pathway: off\n[ambient]\nport: COM4\npassword: case_secret_a\n");
			WriteFileText(caseUpperVpv,
				"[vpv]\npipeline_original_pathway: on\n[ambient]\nport: COM5\ntoken: case_secret_b\n");
			WriteFileText(extlessFirst,
				"[vpv]\nmarker: extless_first\npassword: ext_secret_1\n");
			WriteFileText(extlessSecond,
				"[vpv]\nmarker: extless_second\napi_key: ext_secret_2\n");

			StateReport::Inputs edgeInputs = inputs;
			edgeInputs.localTime = MakeTime(2026, 12, 3, 7, 30, 2, 1);
			edgeInputs.configFiles.clear();
			edgeInputs.configFiles.push_back(Widen(caseLowerVpv));
			edgeInputs.configFiles.push_back(Widen(caseUpperVpv));
			edgeInputs.configFiles.push_back(Widen(extlessFirst));
			edgeInputs.configFiles.push_back(Widen(extlessSecond));

			const StateReport::Result edgeRes = StateReport::Write(edgeInputs);
			Assert::IsTrue(edgeRes.ok, Widen(edgeRes.error).c_str());
			std::vector<StoreZipWriter::ReadEntry> edgeEntries;
			Assert::IsTrue(StoreZipWriter::Read(ReadBytes(edgeRes.path), edgeEntries, &error), Widen(error).c_str());

			std::set<std::string> edgeSeenLower;
			for (const auto& entry : edgeEntries)
			{
				std::string lower = entry.name;
				std::transform(lower.begin(), lower.end(), lower.begin(),
					[](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
				Assert::IsTrue(edgeSeenLower.insert(lower).second,
					Widen("L-3 edge case: duplicate case-insensitive ZIP entry: " + entry.name).c_str());
			}

			const auto* caseFirstEntry = Find(edgeEntries, "config/vpv.cfg");
			const auto* caseSecondEntry = Find(edgeEntries, "config/VPV_2.CFG");
			Assert::IsNotNull(caseFirstEntry, L"L-3 case collision: config/vpv.cfg must exist");
			Assert::IsNotNull(caseSecondEntry, L"L-3 case collision: VPV.CFG must disambiguate to config/VPV_2.CFG");
			Assert::IsTrue(Contains(caseFirstEntry->data, "port: COM4") && Contains(caseFirstEntry->data, "<redacted>"));
			Assert::IsFalse(Contains(caseFirstEntry->data, "case_secret_a"));
			Assert::IsTrue(Contains(caseSecondEntry->data, "port: COM5") && Contains(caseSecondEntry->data, "<redacted>"));
			Assert::IsFalse(Contains(caseSecondEntry->data, "case_secret_b"));

			const auto* extFirstEntry = Find(edgeEntries, "config/customcfg");
			const auto* extSecondEntry = Find(edgeEntries, "config/customcfg_2");
			Assert::IsNotNull(extFirstEntry, L"L-3 extensionless collision: config/customcfg must exist");
			Assert::IsNotNull(extSecondEntry, L"L-3 extensionless collision: second customcfg must become config/customcfg_2");
			Assert::IsTrue(Contains(extFirstEntry->data, "marker: extless_first") && Contains(extFirstEntry->data, "<redacted>"));
			Assert::IsFalse(Contains(extFirstEntry->data, "ext_secret_1"));
			Assert::IsTrue(Contains(extSecondEntry->data, "marker: extless_second") && Contains(extSecondEntry->data, "<redacted>"));
			Assert::IsFalse(Contains(extSecondEntry->data, "ext_secret_2"));

			const auto* edgeManifest = Find(edgeEntries, "manifest.json");
			Assert::IsNotNull(edgeManifest);
			Assert::IsTrue(Contains(edgeManifest->data, "\"config/vpv.cfg\""));
			Assert::IsTrue(Contains(edgeManifest->data, "\"config/VPV_2.CFG\""));
			Assert::IsTrue(Contains(edgeManifest->data, "\"config/customcfg\""));
			Assert::IsTrue(Contains(edgeManifest->data, "\"config/customcfg_2\""));
		}

		BEGIN_TEST_METHOD_ATTRIBUTE(RedactionBlocksParentTraversalOutOfKeptRoots)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Cpu")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(RedactionBlocksParentTraversalOutOfKeptRoots)
		{
			// 1. Raw parent traversal under a kept root must redact completely to <path>.
			// PUBLIC-HYGIENE-OK synthetic path-traversal redaction test fixture
			const std::string rawTraversalInput = "C:\\Windows\\..\\..\\Users\\secret\\Film.mkv";
			const std::string rawTraversal = Redact(rawTraversalInput);
			Assert::AreEqual("<path>", rawTraversal.c_str(), Widen(rawTraversal).c_str());
			Assert::IsFalse(Contains(rawTraversal, "<windows>"), Widen(rawTraversal).c_str());
			Assert::IsFalse(Contains(rawTraversal, "Users"), Widen(rawTraversal).c_str());
			Assert::IsFalse(Contains(rawTraversal, "Film.mkv"), Widen(rawTraversal).c_str());

			// PUBLIC-HYGIENE-OK synthetic path-traversal redaction test fixture
			const std::string fwdTraversal = Redact("C:/Windows/../../Users/secret/Film.mkv");
			Assert::AreEqual("<path>", fwdTraversal.c_str(), Widen(fwdTraversal).c_str());
			Assert::IsFalse(Contains(fwdTraversal, "<windows>"), Widen(fwdTraversal).c_str());
			Assert::IsFalse(Contains(fwdTraversal, "Film.mkv"), Widen(fwdTraversal).c_str());

			// PUBLIC-HYGIENE-OK synthetic path-traversal redaction test fixture
			const std::string vpTraversal = Redact("C:\\Videoprocessor\\vp\\..\\..\\Users\\secret\\Film.mkv");
			Assert::AreEqual("<path>", vpTraversal.c_str(), Widen(vpTraversal).c_str());
			Assert::IsFalse(Contains(vpTraversal, "<vp>"), Widen(vpTraversal).c_str());
			Assert::IsFalse(Contains(vpTraversal, "Film.mkv"), Widen(vpTraversal).c_str());

			// 2. JSON-escaped parent traversal under a kept root must redact to "<path>".
			// PUBLIC-HYGIENE-OK synthetic path-traversal redaction test fixture
			const std::string jsonTraversal = Redact(R"("C:\\Windows\\..\\..\\Users\\secret\\Film.mkv")");
			Assert::AreEqual(R"("<path>")", jsonTraversal.c_str(), Widen(jsonTraversal).c_str());
			Assert::IsFalse(Contains(jsonTraversal, "<windows>"), Widen(jsonTraversal).c_str());
			Assert::IsFalse(Contains(jsonTraversal, "Users"), Widen(jsonTraversal).c_str());
			Assert::IsFalse(Contains(jsonTraversal, "Film.mkv"), Widen(jsonTraversal).c_str());

			// PUBLIC-HYGIENE-OK synthetic path-traversal redaction test fixture
			const std::string jsonObjTraversal = Redact(R"({"log": "C:\\Windows\\..\\..\\Users\\secret\\Film.mkv"})");
			Assert::AreEqual(R"({"log": "<path>"})", jsonObjTraversal.c_str(), Widen(jsonObjTraversal).c_str());

			// 3. Bare trailing ".." (with or without trailing punctuation) must redact to <path>
			//    and must never leave "<windows>\..".
			const std::string bareTrailing = Redact("C:\\Windows\\..");
			Assert::AreEqual("<path>", bareTrailing.c_str(), Widen(bareTrailing).c_str());
			Assert::IsFalse(Contains(bareTrailing, "<windows>"), Widen(bareTrailing).c_str());

			const std::string bareTrailingColon = Redact("See C:\\Windows\\..:");
			Assert::AreEqual("See <path>:", bareTrailingColon.c_str(), Widen(bareTrailingColon).c_str());
			Assert::IsFalse(Contains(bareTrailingColon, "<windows>"), Widen(bareTrailingColon).c_str());

			const std::string bareTrailingJson = Redact(R"("C:\\Windows\\..")");
			Assert::AreEqual(R"("<path>")", bareTrailingJson.c_str(), Widen(bareTrailingJson).c_str());

			// 4. Positive controls: legitimate filename containing ".." inside a component and
			//    sentence-ending periods remain intact under kept roots.
			const std::string dottedComponent = Redact("C:\\Windows\\System32\\foo..bar.dll");
			Assert::AreEqual("<windows>\\System32\\foo..bar.dll", dottedComponent.c_str(),
				Widen(dottedComponent).c_str());

			const std::string sentencePeriodExt = Redact("See C:\\Windows\\foo.txt.");
			Assert::AreEqual("See <windows>\\foo.txt.", sentencePeriodExt.c_str(),
				Widen(sentencePeriodExt).c_str());

			const std::string sentencePeriodNoExt = Redact("See C:\\Windows\\System32.");
			Assert::AreEqual("See <windows>\\System32.", sentencePeriodNoExt.c_str(),
				Widen(sentencePeriodNoExt).c_str());

			// 5. Mandatory in-test negative control: naive kept-root prefix matching without
			//    parent-traversal rejection on the exact same input leaks the escaped path tail.
			const std::string keptPrefix = "C:\\Windows";
			const bool naiveKeptRootMatch = rawTraversalInput.size() > keptPrefix.size()
				&& rawTraversalInput.compare(0, keptPrefix.size(), keptPrefix) == 0
				&& rawTraversalInput[keptPrefix.size()] == '\\';
			Assert::IsTrue(naiveKeptRootMatch,
				L"Negative control: naive prefix check without parent-traversal guard wrongly matches C:\\Windows\\..\\..");
			const std::string naiveOutput = "<windows>" + rawTraversalInput.substr(keptPrefix.size());
			Assert::IsTrue(Contains(naiveOutput, "Users") && Contains(naiveOutput, "Film.mkv"),
				L"Negative control: naive kept-root rewrite leaks escaped path components");
		}
	};

	TEST_CLASS(StateReportSettingsTests)
	{
	public:
		TEST_METHOD(AbsentKeysAreOff)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("settings-absent");
			const std::string& folder = tempDir.path;
			ConfigFile config;
			Assert::IsTrue(LoadConfig(config, folder, "[logging]\nlevel: info\n"));
			StateReportSettings::Settings settings;
			settings.autoReport = true;
			settings.thumbnail = true;
			std::string error;
			Assert::IsTrue(StateReportSettings::Read(config, settings, error));
			Assert::IsFalse(settings.autoReport);
			Assert::IsFalse(settings.thumbnail);
			Assert::IsTrue(error.empty());
		}

		TEST_METHOD(BooleansAreRead)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("settings-true");
			const std::string& folder = tempDir.path;
			ConfigFile config;
			Assert::IsTrue(LoadConfig(config, folder, "[logging]\nauto_report: true\nreport_thumbnail: true\n"));
			StateReportSettings::Settings settings;
			std::string error;
			Assert::IsTrue(StateReportSettings::Read(config, settings, error), Widen(error).c_str());
			Assert::IsTrue(settings.autoReport);
			Assert::IsTrue(settings.thumbnail);

			ConfigFile off;
			Assert::IsTrue(LoadConfig(off, folder, "[logging]\nauto_report: false\nreport_thumbnail: true\n"));
			Assert::IsTrue(StateReportSettings::Read(off, settings, error), Widen(error).c_str());
			Assert::IsFalse(settings.autoReport);
			Assert::IsTrue(settings.thumbnail);
		}

		TEST_METHOD(AnInvalidBooleanKeepsFalseAndReportsAnError)
		{
			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("settings-bad");
			const std::string& folder = tempDir.path;
			ConfigFile config;
			Assert::IsTrue(LoadConfig(config, folder, "[logging]\nauto_report: maybe\n"));
			StateReportSettings::Settings settings;
			std::string error;
			Assert::IsFalse(StateReportSettings::Read(config, settings, error));
			Assert::IsFalse(error.empty());
			Assert::IsFalse(settings.autoReport);
			Assert::IsFalse(settings.thumbnail);
		}

		TEST_METHOD(ChordsParse)
		{
			ACCEL accel = {};
			Assert::IsTrue(StateReportSettings::TryParseChord("Ctrl+Alt+D", accel));
			Assert::AreEqual(static_cast<int>(FVIRTKEY | FCONTROL | FALT), static_cast<int>(accel.fVirt));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(accel.key));
			ACCEL spaced = {};
			Assert::IsTrue(StateReportSettings::TryParseChord("ctrl + alt + d", spaced));
			Assert::AreEqual(static_cast<int>(accel.fVirt), static_cast<int>(spaced.fVirt));
			Assert::AreEqual(static_cast<int>(accel.key), static_cast<int>(spaced.key));
			Assert::IsTrue(StateReportSettings::TryParseChord("Shift+F12", accel));
			Assert::AreEqual(static_cast<int>(FVIRTKEY | FSHIFT), static_cast<int>(accel.fVirt));
			Assert::AreEqual(static_cast<int>(VK_F12), static_cast<int>(accel.key));
			Assert::IsTrue(StateReportSettings::TryParseChord("Esc", accel));
			Assert::AreEqual(static_cast<int>(FVIRTKEY), static_cast<int>(accel.fVirt));
			Assert::AreEqual(static_cast<int>(VK_ESCAPE), static_cast<int>(accel.key));

			const char* const invalid[] = { "", "Ctrl+", "Ctrl+Alt", "Ctrl+DD", "Ctrl+F25", "Ctrl+Alt+D+E" };
			for (const char* chord : invalid)
				Assert::IsFalse(StateReportSettings::TryParseChord(chord, accel), Widen(chord).c_str());
		}

		TEST_METHOD(ShortcutResolution)
		{
			ACCEL accel = {};
			std::string error;
			Assert::IsTrue(StateReportSettings::ResolveShortcut(nullptr, accel, error));
			Assert::AreEqual(static_cast<int>(FVIRTKEY | FCONTROL | FALT), static_cast<int>(accel.fVirt));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(accel.key));
			Assert::IsTrue(error.empty());

			const VpvTestSupport::ScopedTempDir tempDir = TempFolder("shortcut");
			const std::string& folder = tempDir.path;
			ConfigFile absent;
			Assert::IsTrue(LoadConfig(absent, folder, "[shortcuts]\nshow_profiles: Ctrl+P\n"));
			accel = ACCEL();
			Assert::IsTrue(StateReportSettings::ResolveShortcut(&absent, accel, error));
			Assert::AreEqual(static_cast<int>('D'), static_cast<int>(accel.key));

			ConfigFile empty;
			Assert::IsTrue(LoadConfig(empty, folder, "[shortcuts]\nstate_report:\n"));
			Assert::IsFalse(StateReportSettings::ResolveShortcut(&empty, accel, error));
			Assert::IsTrue(error.empty(), L"empty means no shortcut, not an error");

			ConfigFile custom;
			Assert::IsTrue(LoadConfig(custom, folder, "[shortcuts]\nstate_report: Ctrl+Shift+F9\n"));
			Assert::IsTrue(StateReportSettings::ResolveShortcut(&custom, accel, error));
			Assert::AreEqual(static_cast<int>(FVIRTKEY | FCONTROL | FSHIFT), static_cast<int>(accel.fVirt));
			Assert::AreEqual(static_cast<int>(VK_F9), static_cast<int>(accel.key));

			ConfigFile bad;
			Assert::IsTrue(LoadConfig(bad, folder, "[shortcuts]\nstate_report: Hyper+Q\n"));
			Assert::IsFalse(StateReportSettings::ResolveShortcut(&bad, accel, error));
			Assert::IsFalse(error.empty());
		}

		// F75: redact filenames containing spaces and relative paths without eating trailing prose or multi-token logs.
		TEST_METHOD(P1_F75_RedactSpacesInPathsAndRelativePathsPreservesProseAndMultiTokenLines)
		{
			// 1. Absolute path with spaces inside filename preserves trailing prose and punctuation.
			const std::string r1 = Redact("lut=D:\\Films\\Some Film Title.mkv opened");
			Assert::IsFalse(Contains(r1, "Some"), Widen(r1).c_str());
			Assert::IsFalse(Contains(r1, "Film"), Widen(r1).c_str());
			Assert::IsFalse(Contains(r1, ".mkv"), Widen(r1).c_str());
			Assert::IsTrue(Contains(r1, "<path> opened"), Widen(r1).c_str());

			// 2. Relative paths (..\ and ./) with spaces in filename.
			const std::string r2 = Redact("lut=..\\Films\\Living Room LUT.cube");
			Assert::IsFalse(Contains(r2, "Living"), Widen(r2).c_str());
			Assert::IsFalse(Contains(r2, ".cube"), Widen(r2).c_str());
			Assert::AreEqual("lut=<path>", r2.c_str());

			const std::string r3 = Redact("loaded ./my clips/Test Clip.mp4.");
			Assert::IsFalse(Contains(r3, "Test Clip"), Widen(r3).c_str());
			Assert::IsFalse(Contains(r3, ".mp4"), Widen(r3).c_str());
			Assert::AreEqual("loaded <path>.", r3.c_str());

			// 3. UNC path with spaces in filename.
			const std::string r4 = Redact("\\\\nas\\share\\My Luts\\Living room.cube; ok=1");
			Assert::IsFalse(Contains(r4, "Living room"), Widen(r4).c_str());
			Assert::AreEqual("<path>; ok=1", r4.c_str());

			// 4. Negative control: path-like token WITHOUT a file extension must NOT eat subsequent log tokens.
			const std::string r5 = Redact("dir=D:\\Temp\\folder status=ok frames=120");
			Assert::IsTrue(Contains(r5, "<path>"), Widen(r5).c_str());
			Assert::IsTrue(Contains(r5, "status=ok"), Widen(r5).c_str());
			Assert::IsTrue(Contains(r5, "frames=120"), Widen(r5).c_str());

			// 5. Negative control: ordinary prose with no path is untouched.
			Assert::AreEqual("frames=120 dropped=0 mode=standard", Redact("frames=120 dropped=0 mode=standard").c_str());
		}
	};
}
