#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#include "../../samples/common/RgbReadback.h"

#include <wrl/client.h>
#include <detours/detours.h>

#include <chrono>
#include <filesystem>
#include <fstream>
#include <memory>
#include <thread>
#include <string>

#pragma comment(linker, "/EXPORT:DetourFinishHelperProcess,@1,NONAME")
// Make D3D12 available to the engine worker before the game's first DXGI call.
#pragma comment(linker, "/INCLUDE:__imp_D3D12CreateDevice")

namespace
{
	using namespace std::chrono_literals;
	using hydrahook::samples::ReadbackFrame;
	using Microsoft::WRL::ComPtr;

	struct Probe
	{
		PHYDRAHOOK_D3D12_READBACK capture = nullptr;
		bool submitted = false;
		ComPtr<IDXGISwapChain3> chain;
		ComPtr<ID3D12CommandQueue> queue;
		std::jthread worker;
		HANDLE trigger = nullptr;
		bool initialized = false;
		IDXGISwapChain* resizeChain = nullptr;
		bool drainingResize = false;
		bool finished = false;
		bool missingQueueLogged = false;

		~Probe()
		{
			if (trigger)
				CloseHandle(trigger);
		}
	};

	bool CloseCapture(Probe& state, std::chrono::milliseconds timeout)
	{
		if (FAILED(HydraHookD3D12ReadbackDestroy(&state.capture, static_cast<DWORD>(timeout.count()))))
			return false;
		state.chain.Reset();
		state.queue.Reset();
		state.initialized = false;
		state.submitted = false;
		return true;
	}

	HMODULE module = nullptr;
	SRWLOCK gate = SRWLOCK_INIT;
	Probe* probe = nullptr;
	bool stopping = false;

	struct HoldGate
	{
		explicit HoldGate(bool tryOnly = false)
		{
			if (tryOnly)
				held = TryAcquireSRWLockExclusive(&gate) != FALSE;
			else
			{
				AcquireSRWLockExclusive(&gate);
				held = true;
			}
		}

		~HoldGate()
		{
			if (held)
				ReleaseSRWLockExclusive(&gate);
		}

		bool held = false;
	};


	void WriteFrame(const HYDRAHOOK_D3D12_READBACK_FRAME& frame)
	{
		wchar_t path[MAX_PATH]{};
		const auto length = GetModuleFileNameW(module, path, MAX_PATH);
		if (length == 0 || length >= MAX_PATH)
			return;

		const auto name = std::wstring(L"HydraHook-capture-") + std::to_wstring(GetCurrentProcessId()) + L".ppm";
		const auto destination = std::filesystem::path(path).parent_path() / name;
		auto temporary = destination;
		temporary += L".tmp";
		std::ofstream output(temporary, std::ios::binary | std::ios::trunc);
		output << "P6\n" << frame.Width << ' ' << frame.Height << "\n255\n";
		const auto rgb = hydrahook::samples::ToRgb8(frame);
		output.write(reinterpret_cast<const char*>(rgb.data()), static_cast<std::streamsize>(rgb.size()));
		output.close();
		if (!output || !MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(temporary.c_str());
			HydraHookEngineLogError("Capture probe could not write its frame");
			return;
		}
		HydraHookEngineLogInfo("Capture probe wrote %ux%u DXGI format %u", frame.Width, frame.Height,
			static_cast<unsigned>(frame.Format));
	}

	void Worker(std::stop_token stop, Probe* state)
	{
		try
		{
			while (!stop.stop_requested())
			{
				ReadbackFrame frame;
				HRESULT status = S_FALSE;
				{
					HoldGate lock;
					if (state->drainingResize)
						state->drainingResize = !CloseCapture(*state, 0ms);
					if (!state->resizeChain && state->chain && !state->finished)
					{
						if (!state->initialized && WaitForSingleObject(state->trigger, 0) == WAIT_OBJECT_0)
						{
							DXGI_SWAP_CHAIN_DESC1 desc{};
							if (SUCCEEDED(state->chain->GetDesc1(&desc)))
								HydraHookEngineLogInfo("Capture probe swap chain %ux%u DXGI format %u", desc.Width,
									desc.Height, static_cast<unsigned>(desc.Format));
							ComPtr<ID3D12Resource> buffer;
							status = state->chain->GetBuffer(state->chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
							if (SUCCEEDED(status))
							{
								const auto sourceDesc = buffer->GetDesc();
								status = HydraHookD3D12ReadbackCreate(state->queue.Get(), &sourceDesc, &state->capture);
							}
							if (SUCCEEDED(status))
							{
								state->initialized = true;
								status = S_FALSE;
							}
						}
						else if (state->initialized)
							status = HydraHookD3D12ReadbackTryReadLatest(state->capture, &frame);

						if (status != S_FALSE)
						{
							state->finished = true;
							state->drainingResize = !CloseCapture(*state, 1500ms);
						}
					}
					if (state->finished && !state->drainingResize && status == S_FALSE)
						return;
				}
				if (status == S_OK)
					WriteFrame(frame);
				if (FAILED(status))
					HydraHookEngineLogError("Capture probe failed (0x%08X)", static_cast<unsigned>(status));
				std::this_thread::sleep_for(4ms);
			}
		}
		catch (...)
		{
			HydraHookEngineLogError("Capture probe worker failed");
		}
	}

	void PrePresent(IDXGISwapChain* chain, UINT, UINT flags, PHYDRAHOOK_EVT_PRE_EXTENSION)
	{
		if (flags & DXGI_PRESENT_TEST)
			return;
		HoldGate lock(true);
		if (!lock.held || !probe || probe->finished || probe->resizeChain)
			return;
		if (!probe->chain)
		{
			if (WaitForSingleObject(probe->trigger, 0) != WAIT_OBJECT_0)
				return;
			ComPtr<IDXGISwapChain3> candidate;
			HWND window = nullptr;
			if (FAILED(chain->QueryInterface(IID_PPV_ARGS(&candidate))) ||
				FAILED(candidate->GetHwnd(&window)) || window != GetForegroundWindow())
				return;
			ComPtr<ID3D12CommandQueue> presentQueue;
			// Accept the swap chain's queue or an exact association from the engine.
			if (FAILED(chain->GetDevice(IID_PPV_ARGS(&presentQueue))))
				presentQueue.Attach(HydraHookEngineGetVerifiedD3D12CommandQueue(chain));
			if (!presentQueue)
			{
				if (!probe->missingQueueLogged)
				{
					HydraHookEngineLogInfo("Capture probe awaiting a verified presentation queue");
					probe->missingQueueLogged = true;
				}
				return;
			}
			probe->queue = std::move(presentQueue);
			probe->chain = std::move(candidate);
			HydraHookEngineLogInfo("Capture probe acquired a presentation queue");
			return;
		}
		if (probe->initialized && !probe->submitted && static_cast<IDXGISwapChain*>(probe->chain.Get()) == chain)
		{
			ComPtr<ID3D12CommandQueue> currentQueue;
			if (FAILED(chain->GetDevice(IID_PPV_ARGS(&currentQueue))))
				currentQueue.Attach(HydraHookEngineGetVerifiedD3D12CommandQueue(chain));
			if (currentQueue.Get() != probe->queue.Get())
				return;
			ComPtr<ID3D12Resource> buffer;
			HRESULT status = probe->chain->GetBuffer(probe->chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
			if (SUCCEEDED(status))
				status = HydraHookD3D12ReadbackTrySubmit(probe->capture, buffer.Get(), currentQueue.Get());
			probe->submitted = status == S_OK;
			if (FAILED(status))
			{
				probe->finished = true;
				probe->drainingResize = true;
				HydraHookEngineLogError("Capture probe submission failed (0x%08X)", static_cast<unsigned>(status));
			}
		}
	}

	void PreResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_PRE_EXTENSION extension)
	{
		HoldGate lock;
		if (!probe || !probe->chain || static_cast<IDXGISwapChain*>(probe->chain.Get()) != chain)
			return;
		probe->resizeChain = chain;
		probe->drainingResize = !CloseCapture(*probe, 1500ms);
		if (probe->drainingResize)
		{
			HydraHookEngineDeferD3D12Resize(extension);
			HydraHookEngineLogInfo("Capture probe deferred resize while GPU work drains");
		}
	}

	void PostResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_POST_EXTENSION)
	{
		HoldGate lock;
		if (probe && probe->resizeChain == chain)
			probe->resizeChain = nullptr;
	}

	void GameHooked(PHYDRAHOOK_ENGINE engine, HYDRAHOOK_D3D_VERSION version)
	{
		if (version != HydraHookDirect3DVersion12)
			return;
		HoldGate lock;
		if (stopping || probe)
			return;

		try
		{
			auto state = std::make_unique<Probe>();
			const auto event = std::wstring(L"Local\\HydraHook.Capture.") + std::to_wstring(GetCurrentProcessId());
			state->trigger = CreateEventW(nullptr, TRUE, FALSE, event.c_str());
			if (!state->trigger)
			{
				HydraHookEngineLogError("Capture probe could not create the one-shot event");
				return;
			}
			state->worker = std::jthread(Worker, state.get());
			probe = state.release();
			HydraHookEngineLogInfo("Capture probe is ready for its one-shot trigger");

			HYDRAHOOK_D3D12_EVENT_CALLBACKS callbacks;
			HYDRAHOOK_D3D12_EVENT_CALLBACKS_INIT(&callbacks);
			callbacks.EvtHydraHookD3D12PrePresent = PrePresent;
			callbacks.EvtHydraHookD3D12PreResizeBuffers = PreResize;
			callbacks.EvtHydraHookD3D12PostResizeBuffers = PostResize;
			HydraHookEngineSetD3D12EventCallbacks(engine, &callbacks);
		}
		catch (...)
		{
			HydraHookEngineLogError("Capture probe could not start");
		}
	}

	void PreUnhook(PHYDRAHOOK_ENGINE)
	{
		std::unique_ptr<Probe> state;
		{
			HoldGate lock;
			stopping = true;
			state.reset(probe);
			probe = nullptr;
		}
		if (state)
		{
			state->worker.request_stop();
			state->worker.join();
			if (FAILED(HydraHookD3D12ReadbackDestroy(&state->capture, 1500)))
			{
				HydraHookEngineLogError("Capture probe could not confirm GPU completion");
				(void)state.release();
			}
		}
	}

	void PostUnhook(PHYDRAHOOK_ENGINE)
	{
		HoldGate lock;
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
		config.Logging.IsEnabled = TRUE;
		config.Direct3D.HookDirect3D12 = TRUE;
		config.EvtHydraHookGameHooked = GameHooked;
		config.EvtHydraHookGamePreUnhook = PreUnhook;
		config.EvtHydraHookGamePostUnhook = PostUnhook;
		config.Shutdown.DisableThreadQuitMonitoring = TRUE;
		(void)HydraHookEngineCreate(instance, &config, nullptr);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		(void)HydraHookEngineDestroy(instance);
	}
	return TRUE;
}
