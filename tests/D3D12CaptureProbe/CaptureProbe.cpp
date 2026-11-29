#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#include "Game/Game.h"
#include "../../samples/common/D3D12FrameCapture.h"

#include <wrl/client.h>
#include <detours/detours.h>

#include <chrono>
#include <algorithm>
#include <cmath>
#include <cstring>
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
	using hydrahook::samples::CaptureMode;
	using hydrahook::samples::CapturedFrame;
	using hydrahook::samples::D3D12FrameCapture;
	using Microsoft::WRL::ComPtr;

	struct Probe
	{
		D3D12FrameCapture capture;
		ComPtr<IDXGISwapChain3> chain;
		ComPtr<ID3D12CommandQueue> queue;
		std::jthread worker;
		HANDLE trigger = nullptr;
		bool initialized = false;
		bool resizing = false;
		bool finished = false;
		bool missingQueueLogged = false;

		~Probe()
		{
			if (trigger)
				CloseHandle(trigger);
		}
	};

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

	unsigned char LinearHalfToSrgb(std::uint16_t raw)
	{
		const int exponent = (raw >> 10) & 31;
		const int mantissa = raw & 1023;
		if ((raw & 0x8000) != 0 || (exponent == 31 && mantissa != 0))
			return 0;
		const double value = (std::min)(1.0, exponent == 0 ? std::ldexp(mantissa, -24) :
			std::ldexp(mantissa + 1024, exponent - 25));
		const double srgb = value <= 0.0031308 ? 12.92 * value : 1.055 * std::pow(value, 1.0 / 2.4) - 0.055;
		return static_cast<unsigned char>(std::lround(srgb * 255));
	}

	void WriteFrame(const CapturedFrame& frame)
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
		output << "P6\n" << frame.width << ' ' << frame.height << "\n255\n";
		const bool bgra = frame.format == DXGI_FORMAT_B8G8R8A8_UNORM;
		std::vector<unsigned char> row(static_cast<std::size_t>(frame.width) * 3);
		for (UINT y = 0; y < frame.height; ++y)
		{
			const auto* source = frame.pixels.data() + static_cast<std::size_t>(y) * frame.rowPitch;
			for (UINT x = 0; x < frame.width; ++x)
			{
				if (frame.format == DXGI_FORMAT_R10G10B10A2_UNORM)
				{
					std::uint32_t packed;
					std::memcpy(&packed, source + x * 4, sizeof(packed));
					for (unsigned channel = 0; channel < 3; ++channel)
					{
						const auto component = (packed >> (10 * channel)) & 1023;
						row[x * 3 + channel] = static_cast<unsigned char>((component * 255 + 511) / 1023);
					}
				}
				else if (frame.format == DXGI_FORMAT_R16G16B16A16_FLOAT)
				{
					std::uint16_t rgba[4];
					std::memcpy(rgba, source + x * 8, sizeof(rgba));
					for (unsigned channel = 0; channel < 3; ++channel)
						row[x * 3 + channel] = LinearHalfToSrgb(rgba[channel]);
				}
				else
				{
					row[x * 3] = std::to_integer<unsigned char>(source[x * 4 + (bgra ? 2 : 0)]);
					row[x * 3 + 1] = std::to_integer<unsigned char>(source[x * 4 + 1]);
					row[x * 3 + 2] = std::to_integer<unsigned char>(source[x * 4 + (bgra ? 0 : 2)]);
				}
			}
			output.write(reinterpret_cast<const char*>(row.data()), static_cast<std::streamsize>(row.size()));
		}
		output.close();
		if (!output || !MoveFileExW(temporary.c_str(), destination.c_str(), MOVEFILE_REPLACE_EXISTING))
		{
			DeleteFileW(temporary.c_str());
			HydraHookEngineLogError("Capture probe could not write its frame");
			return;
		}
		HydraHookEngineLogInfo("Capture probe wrote %ux%u DXGI format %u", frame.width, frame.height,
			static_cast<unsigned>(frame.format));
	}

	void Worker(std::stop_token stop, Probe* state)
	{
		try
		{
			while (!stop.stop_requested())
			{
				CapturedFrame frame;
				HRESULT status = S_FALSE;
				{
					HoldGate lock;
					if (!state->resizing && state->chain && !state->finished)
					{
						if (!state->initialized && WaitForSingleObject(state->trigger, 0) == WAIT_OBJECT_0)
						{
							DXGI_SWAP_CHAIN_DESC1 desc{};
							if (SUCCEEDED(state->chain->GetDesc1(&desc)))
								HydraHookEngineLogInfo("Capture probe swap chain %ux%u DXGI format %u", desc.Width,
									desc.Height, static_cast<unsigned>(desc.Format));
							status = state->capture.Initialize(*state->chain.Get(), *state->queue.Get());
							if (SUCCEEDED(status))
							{
								state->capture.SetMode(CaptureMode::OnDemand);
								state->capture.RequestCapture();
								state->initialized = true;
								status = S_FALSE;
							}
						}
						else if (state->initialized)
							status = state->capture.TryReadLatest(frame);

						if (status != S_FALSE)
						{
							state->finished = true;
							if (SUCCEEDED(state->capture.Close(1500ms)))
							{
								state->chain.Reset();
								state->queue.Reset();
								state->initialized = false;
							}
						}
					}
					if (state->finished && status == S_FALSE)
						return;
				}
				if (status == S_OK)
				{
					WriteFrame(frame);
					return;
				}
				if (FAILED(status))
				{
					HydraHookEngineLogError("Capture probe failed (0x%08X)", static_cast<unsigned>(status));
					return;
				}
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
		if (!lock.held || !probe || probe->finished || probe->resizing)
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
			// A queue returned by the swap chain itself is suitable. The engine's exact
			// creation record is the other supported source.
			if (FAILED(chain->GetDevice(IID_PPV_ARGS(&presentQueue))))
				presentQueue.Attach(GetD3D12CommandQueueForSwapChain(chain, true));
			if (!presentQueue)
			{
				if (!probe->missingQueueLogged)
				{
					HydraHookEngineLogInfo("Capture probe awaiting a swap chain with a recorded presentation queue");
					probe->missingQueueLogged = true;
				}
				return;
			}
			probe->queue = std::move(presentQueue);
			probe->chain = std::move(candidate);
			HydraHookEngineLogInfo("Capture probe acquired a presentation queue");
			return;
		}
		if (probe->initialized && static_cast<IDXGISwapChain*>(probe->chain.Get()) == chain)
		{
			const HRESULT status = probe->capture.TryCapture();
			if (FAILED(status))
			{
				probe->finished = true;
				HydraHookEngineLogError("Capture probe submission failed (0x%08X)", static_cast<unsigned>(status));
			}
		}
	}

	void PreResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_PRE_EXTENSION)
	{
		HoldGate lock;
		if (!probe || !probe->chain || static_cast<IDXGISwapChain*>(probe->chain.Get()) != chain)
			return;
		probe->resizing = true;
		if (SUCCEEDED(probe->capture.Close(1500ms)))
		{
			probe->chain.Reset();
			probe->queue.Reset();
			probe->initialized = false;
		}
		else
		{
			probe->finished = true;
			HydraHookEngineLogError("Capture probe could not drain before resize");
		}
	}

	void PostResize(IDXGISwapChain*, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_POST_EXTENSION)
	{
		HoldGate lock;
		if (probe)
			probe->resizing = false;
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
			if (FAILED(state->capture.Close(1500ms)))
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
		(void)HydraHookEngineCreateInternal(instance, &config, nullptr, false);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		(void)HydraHookEngineDestroy(instance);
	}
	return TRUE;
}
