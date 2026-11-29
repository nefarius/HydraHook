#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#include "Game/Game.h"
#include "../common/RgbReadback.h"
#include "Overlay.h"

#include <detours/detours.h>
#include <wrl/client.h>

#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <thread>

#pragma comment(linker, "/EXPORT:DetourFinishHelperProcess,@1,NONAME")
#pragma comment(linker, "/INCLUDE:__imp_D3D12CreateDevice")

namespace
{
	using namespace std::chrono_literals;
	using Clock = std::chrono::steady_clock;
	using namespace hydrahook::samples;
	using Microsoft::WRL::ComPtr;

	struct Session
	{
		D3D12FrameCapture capture;
		locksmith::Overlay overlay;
		ComPtr<IDXGISwapChain3> chain;
		ComPtr<ID3D12CommandQueue> queue;
		std::jthread worker;
		std::optional<locksmith::Hint> hint;
		Clock::time_point hintTime{};
		std::uint64_t generation = 0;
		bool initialized = false;
		bool resizing = false;
		bool failed = false;
	};

	HMODULE module = nullptr;
	std::mutex gate;
	Session* session = nullptr;
	bool stopping = false;

	bool CloseGraphics(Session& s)
	{
		s.hint.reset();
		s.initialized = false;
		const bool clearedOverlay = s.overlay.Close();
		const bool clearedCapture = SUCCEEDED(s.capture.Close(1500ms));
		if (!clearedOverlay || !clearedCapture)
			return false;
		s.chain.Reset();
		s.queue.Reset();
		return true;
	}

	void Work(std::stop_token stop, Session* s)
	{
		try
		{
			wchar_t path[MAX_PATH]{};
			const auto length = GetModuleFileNameW(module, path, MAX_PATH);
			if (length == 0 || length >= MAX_PATH)
				throw std::runtime_error("could not resolve the profile path");
			const auto profile = std::filesystem::path(path).parent_path() / L"Locksmith-profile.txt";
			std::ifstream input(profile);
			if (!input)
				throw std::runtime_error("Locksmith-profile.txt is missing");
			locksmith::Guidance guidance(locksmith::ReadPuzzle(input));
			HydraHookEngineLogInfo("Locksmith profile loaded");

			std::uint64_t lastGeneration = 0;
			while (!stop.stop_requested())
			{
				CapturedFrame frame;
				std::uint64_t generation = 0;
				HRESULT status = S_FALSE;
				{
					std::lock_guard lock(gate);
					if (s->failed)
						return;
					if (!s->resizing && s->chain)
					{
						if (!s->initialized)
						{
							status = s->capture.Initialize(*s->chain.Get(), *s->queue.Get());
							if (FAILED(status) || !s->overlay.Initialize(*s->chain.Get(), *s->queue.Get()))
							{
								s->failed = true;
								HydraHookEngineLogError("Locksmith could not initialize capture and overlay (0x%08X)",
									static_cast<unsigned>(status));
								return;
							}
							s->capture.SetMode(CaptureMode::Periodic);
							s->initialized = true;
							HydraHookEngineLogInfo("Locksmith D3D12 capture and overlay initialized");
						}
						status = s->capture.TryReadLatest(frame);
						generation = s->generation;
					}
				}
				if (FAILED(status))
				{
					std::lock_guard lock(gate);
					s->hint.reset();
					s->failed = true;
					HydraHookEngineLogError("Locksmith readback failed (0x%08X)", static_cast<unsigned>(status));
					return;
				}
				if (status == S_OK)
				{
					if (generation != lastGeneration)
					{
						guidance.Reset();
						lastGeneration = generation;
					}
					const auto rgb = ToRgb8(frame);
					const auto reading = locksmith::vision::ReadSixPlateDoor({frame.width, frame.height, frame.width * 3, rgb});
					const auto hint = guidance.Observe(reading, stop);
					std::lock_guard lock(gate);
					if (generation == s->generation && !s->failed)
					{
						if (hint && hint != s->hint)
							HydraHookEngineLogInfo("Locksmith next plate %zu, %c, %zu moves left (selected %zu)",
								hint->plate + 1, hint->key, hint->remaining, hint->selected + 1);
						s->hint = hint;
						s->hintTime = frame.timestamp;
					}
				}
				else
					std::this_thread::sleep_for(5ms);
			}
		}
		catch (const std::exception& error)
		{
			std::lock_guard lock(gate);
			s->failed = true;
			s->hint.reset();
			HydraHookEngineLogError("Locksmith worker failed: %s", error.what());
		}
	}

	void PrePresent(IDXGISwapChain* chain, UINT, UINT flags, PHYDRAHOOK_EVT_PRE_EXTENSION)
	{
		if (flags & DXGI_PRESENT_TEST)
			return;
		std::unique_lock lock(gate, std::try_to_lock);
		if (!lock.owns_lock() || !session || session->resizing || session->failed)
			return;
		auto& s = *session;
		if (!s.chain)
		{
			ComPtr<IDXGISwapChain3> candidate;
			HWND window = nullptr;
			if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&candidate))) ||
				FAILED(candidate->GetHwnd(&window)) || window != GetForegroundWindow())
				return;
			ComPtr<ID3D12CommandQueue> queue;
			if (FAILED(chain->GetDevice(IID_PPV_ARGS(&queue))))
				queue.Attach(GetD3D12CommandQueueForSwapChain(chain, true));
			if (queue)
			{
				s.chain = std::move(candidate);
				s.queue = std::move(queue);
			}
			return;
		}
		if (!s.initialized || static_cast<IDXGISwapChain*>(s.chain.Get()) != chain)
			return;
		const auto hr = s.capture.TryCapture();
		if (FAILED(hr))
		{
			s.failed = true;
			s.hint.reset();
			return;
		}
		if (s.hint && Clock::now() - s.hintTime < 800ms)
			s.overlay.Draw(*s.chain.Get(), *s.hint);
	}

	void PreResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_PRE_EXTENSION)
	{
		std::lock_guard lock(gate);
		if (!session || static_cast<IDXGISwapChain*>(session->chain.Get()) != chain)
			return;
		session->resizing = true;
		++session->generation;
		if (!CloseGraphics(*session))
			session->failed = true;
	}

	void PostResize(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_POST_EXTENSION)
	{
		std::lock_guard lock(gate);
		if (session)
			session->resizing = false;
	}

	void GameHooked(PHYDRAHOOK_ENGINE engine, HYDRAHOOK_D3D_VERSION version)
	{
		if (version != HydraHookDirect3DVersion12)
			return;
		std::lock_guard lock(gate);
		if (stopping || session)
			return;
		try
		{
			auto s = std::make_unique<Session>();
			s->worker = std::jthread(Work, s.get());
			session = s.release();
			HYDRAHOOK_D3D12_EVENT_CALLBACKS callbacks;
			HYDRAHOOK_D3D12_EVENT_CALLBACKS_INIT(&callbacks);
			callbacks.EvtHydraHookD3D12PrePresent = PrePresent;
			callbacks.EvtHydraHookD3D12PreResizeBuffers = PreResize;
			callbacks.EvtHydraHookD3D12PostResizeBuffers = PostResize;
			HydraHookEngineSetD3D12EventCallbacks(engine, &callbacks);
		}
		catch (...)
		{
			HydraHookEngineLogError("Locksmith worker could not start");
		}
	}

	void PreUnhook(PHYDRAHOOK_ENGINE)
	{
		std::unique_ptr<Session> s;
		{
			std::lock_guard lock(gate);
			stopping = true;
			s.reset(session);
			session = nullptr;
		}
		if (s)
		{
			s->worker.request_stop();
			s->worker.join();
			if (!CloseGraphics(*s))
			{
				HydraHookEngineLogError("Locksmith retained graphics resources after an incomplete drain");
				(void)s.release();
			}
		}
	}

	void PostUnhook(PHYDRAHOOK_ENGINE)
	{
		std::lock_guard lock(gate);
		stopping = false;
	}
}

BOOL WINAPI DllMain(HINSTANCE instance, DWORD reason, LPVOID)
{
	if (reason == DLL_PROCESS_ATTACH)
	{
		if (DetourIsHelperProcess())
			return TRUE;
		DetourRestoreAfterWith();
		module = instance;
		DisableThreadLibraryCalls(instance);
		HYDRAHOOK_ENGINE_CONFIG config;
		HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
		config.Direct3D.HookDirect3D12 = TRUE;
		config.EvtHydraHookGameHooked = GameHooked;
		config.EvtHydraHookGamePreUnhook = PreUnhook;
		config.EvtHydraHookGamePostUnhook = PostUnhook;
		(void)HydraHookEngineCreateInternal(instance, &config, nullptr, false);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		(void)HydraHookEngineDestroy(instance);
	}
	return TRUE;
}
