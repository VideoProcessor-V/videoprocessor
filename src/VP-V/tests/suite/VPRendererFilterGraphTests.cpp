#include "pch.h"
#include "CppUnitTest.h"

// VP Renderer DirectShow filter, end to end on real hardware (owner-run, gated):
//   File Source (Async) -> splitter / LAV Splitter (Intelligent Connect)
//     -> LAV Video Decoder when installed (else whatever DirectShow picks)
//     -> VP Renderer (VPRendererFilter.ax next to this test DLL, created from
//        the module directly: nothing is registered)
// The renderer loads x64\<Configuration>\vprenderer\VideoProcessorVPRenderer.dll,
// opens the GPU and presents into a small window on the desktop.
//
// Gate (as RendererCaptureHarnessTests):
//   VP_TEST_GPU=hardware          run (otherwise "SKIP-NO-GPU <name>" and pass)
//   VP_TEST_REQUIRE_GPU=1         that skip fails instead
//   VP_TEST_FILTER_CLIP=<path>    the clip to play (required when running;
//                                 "SKIP-NO-FOOTAGE <name>" without it, which
//                                 fails under VP_TEST_REQUIRE_FOOTAGE=1)
//   VP_TEST_FILTER_SECONDS=<n>    play time per phase (default 5)
// The renderer's log goes to %LOCALAPPDATA%\VideoProcessor\logs\vprfilter.log
// (or VP_RENDERER_FILTER_LOG).

#include <dshow.h>
#include <atlbase.h>

#include "../VideoProcessor-VPRendererFilter/VPRendererFilterRegistration.h"
#include <VP-V/tests/support/HardwarePrerequisites.h>
#include <VP-V/tests/SettingsTestSupport.h>

#include <algorithm>
#include <cstdlib>
#include <string>

using namespace Microsoft::VisualStudio::CppUnitTestFramework;


namespace
{
	// LAV Video Decoder's CLSID (LAV Filters, public).
	const CLSID kClsidLavVideo = { 0xEE30215D, 0x164F, 0x4A92,
		{ 0xA4, 0xEB, 0x9D, 0x4C, 0x13, 0x39, 0x0F, 0x9F } };

	std::string Env(const char* name)
	{
		char* v = nullptr;
		size_t n = 0;
		std::string value;
		if (_dupenv_s(&v, &n, name) == 0 && v)
			value = v;
		std::free(v);
		return value;
	}

	std::wstring Wide(const std::string& s) { return std::wstring(s.begin(), s.end()); }

	// The gate; false = the caller returns (the test passes with the HardwarePrerequisites marker).
	bool GateOrSkip(const char* name, std::wstring& clip)
	{
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Gpu, name,
			Env("VP_TEST_GPU") == "hardware", "set VP_TEST_GPU=hardware"))
			return false;
		const std::string path = Env("VP_TEST_FILTER_CLIP");
		const bool haveClip = !path.empty() && GetFileAttributesA(path.c_str()) != INVALID_FILE_ATTRIBUTES;
		if (!HardwarePrerequisites::RequireOrSkip(HardwarePrerequisites::Kind::Footage, name,
			haveClip, "set VP_TEST_FILTER_CLIP to a video file"))
			return false;
		clip = Wide(path);
		return true;
	}

	std::wstring TestDirectory()
	{
		wchar_t path[MAX_PATH * 2] = {};
		HMODULE self = nullptr;
		GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
			GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
			reinterpret_cast<LPCWSTR>(&TestDirectory), &self);
		GetModuleFileNameW(self, path, static_cast<DWORD>(_countof(path)));
		std::wstring dir(path);
		return dir.substr(0, dir.find_last_of(L"\\/"));
	}

	// The filter straight from its module (DllGetClassObject), so no
	// registration is needed. The module stays loaded for the process.
	HRESULT CreateVPRenderer(IBaseFilter** filter, std::wstring& detail)
	{
		const std::wstring path = SettingsTestSupport::ResolveBesideOrParentW(TestDirectory(), L"VPRendererFilter.ax");
		HMODULE module = LoadLibraryExW(path.c_str(), nullptr, LOAD_WITH_ALTERED_SEARCH_PATH);
		if (!module)
		{
			detail = L"cannot load " + path;
			return HRESULT_FROM_WIN32(GetLastError());
		}
		typedef HRESULT(STDAPICALLTYPE* GetClassObjectFn)(REFCLSID, REFIID, void**);
		const GetClassObjectFn getClassObject = reinterpret_cast<GetClassObjectFn>(
			GetProcAddress(module, "DllGetClassObject"));
		if (!getClassObject)
		{
			detail = L"DllGetClassObject missing";
			return E_NOINTERFACE;
		}
		CComPtr<IClassFactory> factory;
		const HRESULT hr = getClassObject(VPRendererFilter::kClsidVPRendererFilter, IID_IClassFactory, reinterpret_cast<void**>(&factory));
		if (FAILED(hr))
		{
			detail = L"DllGetClassObject failed";
			return hr;
		}
		return factory->CreateInstance(nullptr, IID_IBaseFilter, reinterpret_cast<void**>(filter));
	}

	struct ScopedComInit
	{
		HRESULT hr = E_FAIL;
		explicit ScopedComInit(DWORD coinit) : hr(CoInitializeEx(nullptr, coinit)) {}
		~ScopedComInit()
		{
			if (SUCCEEDED(hr))
				CoUninitialize();
		}
		ScopedComInit(const ScopedComInit&) = delete;
		ScopedComInit& operator=(const ScopedComInit&) = delete;
	};

	struct ScopedOwnerWindow
	{
		HWND hwnd = nullptr;
		explicit ScopedOwnerWindow(HWND h) : hwnd(h) {}
		~ScopedOwnerWindow()
		{
			Destroy();
		}
		void Destroy()
		{
			if (hwnd != nullptr)
			{
				DestroyWindow(hwnd);
				hwnd = nullptr;
			}
		}
		ScopedOwnerWindow(const ScopedOwnerWindow&) = delete;
		ScopedOwnerWindow& operator=(const ScopedOwnerWindow&) = delete;
	};

	struct ScopedGraphTeardown
	{
		CComQIPtr<IMediaControl>& control;
		CComQIPtr<IVideoWindow>& window;
		ScopedGraphTeardown(CComQIPtr<IMediaControl>& c, CComQIPtr<IVideoWindow>& w) : control(c), window(w) {}
		~ScopedGraphTeardown()
		{
			if (control != nullptr)
				(void)control->Stop();
			if (window != nullptr)
			{
				(void)window->put_Visible(OAFALSE);
				(void)window->put_Owner(0);
			}
		}
		ScopedGraphTeardown(const ScopedGraphTeardown&) = delete;
		ScopedGraphTeardown& operator=(const ScopedGraphTeardown&) = delete;
	};

	HWND CreateOwnerWindow()
	{
		WNDCLASSW wc = {};
		wc.lpfnWndProc = DefWindowProcW;
		wc.hInstance = GetModuleHandleW(nullptr);
		wc.lpszClassName = L"VPRendererFilterGraphTestOwner";
		RegisterClassW(&wc);
		HWND hwnd = CreateWindowExW(0, wc.lpszClassName, L"VP Renderer graph test",
			WS_OVERLAPPEDWINDOW | WS_VISIBLE, 40, 40, 960, 540, nullptr, nullptr, wc.hInstance, nullptr);
		return hwnd;
	}

	void PumpFor(DWORD ms, IMediaEventEx* events, long* abortCode)
	{
		const DWORD end = GetTickCount() + ms;
		while (static_cast<long>(end - GetTickCount()) > 0)
		{
			MSG msg;
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
			{
				TranslateMessage(&msg);
				DispatchMessageW(&msg);
			}
			long code = 0;
			LONG_PTR p1 = 0, p2 = 0;
			while (events && SUCCEEDED(events->GetEvent(&code, &p1, &p2, 0)))
			{
				if (code == EC_ERRORABORT || code == EC_USERABORT)
					*abortCode = code;
				events->FreeEventParams(code, p1, p2);
			}
			Sleep(10);
		}
	}

	bool WaitForEvent(IMediaEventEx* events, long wanted, DWORD ms)
	{
		const DWORD end = GetTickCount() + ms;
		while (static_cast<long>(end - GetTickCount()) > 0)
		{
			MSG msg;
			while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
				DispatchMessageW(&msg);
			long code = 0;
			LONG_PTR p1 = 0, p2 = 0;
			if (SUCCEEDED(events->GetEvent(&code, &p1, &p2, 10)))
			{
				events->FreeEventParams(code, p1, p2);
				if (code == wanted)
					return true;
			}
		}
		return false;
	}
}


namespace VideoProcessorTest
{
	TEST_CLASS(VPRendererFilterGraphTests)
	{
	public:
		BEGIN_TEST_METHOD_ATTRIBUTE(FileSourceLavVpRendererPlaysSeeksStepsAndStops)
			TEST_METHOD_ATTRIBUTE(L"Category", L"Footage")
			TEST_METHOD_ATTRIBUTE(L"Category", L"GpuHardware")
		END_TEST_METHOD_ATTRIBUTE()
		TEST_METHOD(FileSourceLavVpRendererPlaysSeeksStepsAndStops)
		{
			std::wstring clip;
			if (!GateOrSkip("FileSourceLavVpRendererPlaysSeeksStepsAndStops", clip))
				return;
			const std::string secondsText = Env("VP_TEST_FILTER_SECONDS");
			const DWORD phaseMs = static_cast<DWORD>(
				(secondsText.empty() ? 5 : (std::max)(1, std::atoi(secondsText.c_str()))) * 1000);

			// S_FALSE / RPC_E_CHANGED_MODE: COM is already up on this thread.
			// Reverse-destruction order: graphTeardown -> COM interfaces -> owner window -> COM init.
			ScopedComInit comInit(COINIT_APARTMENTTHREADED);
			{
				ScopedOwnerWindow owner(CreateOwnerWindow());
				Assert::IsNotNull(owner.hwnd, L"CreateOwnerWindow");

				CComPtr<IGraphBuilder> graph;
				CComPtr<IBaseFilter> renderer;
				CComPtr<IBaseFilter> source;
				CComPtr<IBaseFilter> lav;
				CComPtr<ICaptureGraphBuilder2> builder;
				CComQIPtr<IVideoWindow> window;
				CComQIPtr<IBasicVideo2> basic;
				CComQIPtr<IMediaControl> control;
				CComQIPtr<IMediaEventEx> events;
				CComQIPtr<IMediaSeeking> seeking;
				CComQIPtr<IQualProp, &IID_IQualProp> quality;
				ScopedGraphTeardown graphTeardown(control, window);

				Assert::IsTrue(SUCCEEDED(graph.CoCreateInstance(CLSID_FilterGraph)), L"FilterGraph");

				std::wstring detail;
				const HRESULT created = CreateVPRenderer(&renderer, detail);
				Assert::IsTrue(SUCCEEDED(created), (L"VP Renderer: " + detail).c_str());
				Assert::IsTrue(SUCCEEDED(graph->AddFilter(renderer, L"VP Renderer")));

				Assert::IsTrue(SUCCEEDED(graph->AddSourceFilter(clip.c_str(), L"Source", &source)),
					(L"AddSourceFilter " + clip).c_str());

				const bool haveLav = SUCCEEDED(lav.CoCreateInstance(kClsidLavVideo)) &&
					SUCCEEDED(graph->AddFilter(lav, L"LAV Video Decoder"));
				Logger::WriteMessage(haveLav ? "LAV Video Decoder: installed, used\n" :
					"LAV Video Decoder: not installed; Intelligent Connect picks the decoder\n");

				Assert::IsTrue(SUCCEEDED(builder.CoCreateInstance(CLSID_CaptureGraphBuilder2)));
				Assert::IsTrue(SUCCEEDED(builder->SetFiltergraph(graph)));
				const HRESULT connected = builder->RenderStream(nullptr, &MEDIATYPE_Video, source,
					haveLav ? lav.p : nullptr, renderer);
				Assert::IsTrue(SUCCEEDED(connected),
					L"source -> decoder -> VP Renderer did not connect (see vprfilter.log: media type / plugin refusal)");

				// The player's role: own the video window.
				window = renderer;
				Assert::IsTrue(window != nullptr, L"IVideoWindow");
				Assert::IsTrue(SUCCEEDED(window->put_Owner(reinterpret_cast<OAHWND>(owner.hwnd))), L"put_Owner");
				Assert::IsTrue(SUCCEEDED(window->put_WindowStyle(WS_CHILD | WS_CLIPSIBLINGS | WS_CLIPCHILDREN)), L"put_WindowStyle");
				RECT rc = {};
				GetClientRect(owner.hwnd, &rc);
				Assert::IsTrue(SUCCEEDED(window->SetWindowPosition(0, 0, rc.right, rc.bottom)), L"SetWindowPosition");
				Assert::IsTrue(SUCCEEDED(window->put_Visible(OATRUE)), L"put_Visible");

				basic = renderer;
				long width = 0, height = 0;
				Assert::IsTrue(basic && SUCCEEDED(basic->GetVideoSize(&width, &height)));
				Assert::IsTrue(width > 0 && height > 0, L"zero video size (MPC would treat it as audio only)");

				control = graph;
				events = graph;
				seeking = graph;
				quality = renderer;
				Assert::IsTrue(control && events && seeking && quality, L"graph control/events/seeking/quality interfaces");
				long abortCode = 0;

				// Play.
				Assert::IsTrue(SUCCEEDED(control->Run()));
				PumpFor(phaseMs, events, &abortCode);
				int drawn = 0, dropped = 0;
				Assert::IsTrue(SUCCEEDED(quality->get_FramesDrawn(&drawn)), L"get_FramesDrawn");
				Assert::IsTrue(SUCCEEDED(quality->get_FramesDroppedInRenderer(&dropped)), L"get_FramesDroppedInRenderer");
				Logger::WriteMessage(("play: drawn " + std::to_string(drawn) + " dropped " +
					std::to_string(dropped) + "\n").c_str());
				Assert::AreEqual(0L, abortCode, L"the graph aborted while playing");
				Assert::IsTrue(drawn > 0, L"no frame reached VP");
				Assert::AreEqual(0, dropped, L"the VP renderer dropped file frames");

				// Seek to the start (flush + new segment: a discontinuity for VP).
				{
					LONGLONG zero = 0;
					Assert::IsTrue(SUCCEEDED(seeking->SetPositions(&zero, AM_SEEKING_AbsolutePositioning,
						nullptr, AM_SEEKING_NoPositioning)));
					PumpFor(phaseMs / 2, events, &abortCode);
					int afterSeek = 0;
					Assert::IsTrue(SUCCEEDED(quality->get_FramesDrawn(&afterSeek)), L"get_FramesDrawn after seek");
					Assert::IsTrue(afterSeek > drawn, L"no frames after the seek");
					drawn = afterSeek;
				}

				// Pause and step one frame (asserted where the VP renderer advertises IVideoFrameStep).
				Assert::IsTrue(SUCCEEDED(control->Pause()));
				PumpFor(500, events, &abortCode);
				CComQIPtr<IVideoFrameStep> step(graph);
				Assert::IsTrue(step != nullptr, L"IVideoFrameStep on graph");
				if (step->CanStep(0, nullptr) == S_OK)
				{
					Assert::IsTrue(SUCCEEDED(step->Step(1, nullptr)));
					Assert::IsTrue(WaitForEvent(events, EC_STEP_COMPLETE, 5000), L"no EC_STEP_COMPLETE");
				}
				else
					Logger::WriteMessage("frame step: the graph does not offer IVideoFrameStep stepping\n");

				// Run again at a different rate when the source allows it (motion off in VP).
				if (SUCCEEDED(seeking->SetRate(2.0)))
				{
					double activeRate = 0.0;
					Assert::IsTrue(SUCCEEDED(seeking->GetRate(&activeRate)), L"GetRate at 2x");
					Assert::AreEqual(2.0, activeRate, 1e-6, L"active playback rate must be 2.0");
					Assert::IsTrue(SUCCEEDED(control->Run()));
					PumpFor(phaseMs / 2, events, &abortCode);
					int afterRate = 0;
					Assert::IsTrue(SUCCEEDED(quality->get_FramesDrawn(&afterRate)), L"get_FramesDrawn at 2x rate");
					Assert::IsTrue(afterRate > drawn, L"no frames drawn at 2x rate");
					drawn = afterRate;
					Assert::IsTrue(SUCCEEDED(seeking->SetRate(1.0)), L"restore 1x rate");
					Assert::IsTrue(SUCCEEDED(seeking->GetRate(&activeRate)), L"GetRate after restoring 1x");
					Assert::AreEqual(1.0, activeRate, 1e-6, L"active playback rate must restore to 1.0");
				}

				Assert::IsTrue(SUCCEEDED(control->Stop()));
				Assert::AreEqual(0L, abortCode, L"the graph aborted");
				Assert::IsTrue(SUCCEEDED(quality->get_FramesDroppedInRenderer(&dropped)), L"get_FramesDroppedInRenderer after stop");
				Assert::AreEqual(0, dropped, L"the VP renderer dropped file frames");

				Assert::IsTrue(SUCCEEDED(window->put_Visible(OAFALSE)), L"put_Visible(OAFALSE)");
				Assert::IsTrue(SUCCEEDED(window->put_Owner(0)), L"put_Owner(0)");
				owner.Destroy();
			}
		}
	};
}
