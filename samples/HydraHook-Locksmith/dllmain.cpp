#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <HydraHook/Engine/HydraHookCore.h>
#include <HydraHook/Engine/HydraHookDirect3D12.h>
#include "../common/RgbReadback.h"
#include "CaptureCadence.h"
#include "Overlay.h"

#include <wrl/client.h>
#include <detours/detours.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <stdexcept>
#include <utility>
#include <thread>
#include <vector>

#pragma comment(linker, "/EXPORT:DetourFinishHelperProcess,@1,NONAME")
#pragma comment(linker, "/INCLUDE:__imp_D3D12CreateDevice")

namespace
{
	using namespace std::chrono_literals;
	using Clock = std::chrono::steady_clock;
	using namespace hydrahook::samples;
	using Microsoft::WRL::ComPtr;
	constexpr char LockKeys[]{'A', 'D', 'W', 'S', 'R', VK_ESCAPE};
	struct KeyEvent
	{
		char key;
		Clock::time_point time;
	};

	struct Session
	{
		PHYDRAHOOK_D3D12_READBACK capture = nullptr;
		std::mutex capturePoll;
		locksmith::CaptureCadence captureCadence;
		locksmith::Overlay overlay;
		locksmith::OverlayState display;
		ComPtr<IDXGISwapChain3> chain;
		ComPtr<ID3D12CommandQueue> queue;
		std::jthread worker;
		std::optional<locksmith::LearningView> view;
		Clock::time_point hintTime{};
		HWND window = nullptr;
		std::array<KeyEvent, 8> keys{};
		std::size_t keyCount = 0;
		std::size_t effectCount = 0;
		unsigned keysDown = 0;
		bool focused = false;
		bool hotkeyDown = false;
		locksmith::AutoConfirmation confirmation;
		std::size_t confirmedDimPlates = 0;
		bool resumeRequested = false;
		std::optional<Clock::time_point> autoRequest;
		locksmith::AutoRun automatic;
		char heldKey = 0;
		Clock::time_point releaseAt{};
		std::uint64_t generation = 0;
		bool initialized = false;
		bool readbackLogged = false;
		IDXGISwapChain* resizeChain = nullptr;
		bool drainingResize = false;
		bool drainingQueue = false;
		bool missingQueueLogged = false;
		bool allowRuntimeQueue = false;
		bool usingRuntimeQueue = false;
		bool runtimeQueueChanged = false;
		bool failed = false;

		void ClearView()
		{
			view.reset();
			display = {};
		}
	};

	HMODULE module = nullptr;
	std::mutex gate;
	OverlayDrawStats overlayStats("Locksmith");
	Session* session = nullptr;
	bool stopping = false;

	bool SendKey(char key, bool release)
	{
		INPUT input{};
		input.type = INPUT_KEYBOARD;
		input.ki.wVk = static_cast<WORD>(key);
		input.ki.dwFlags = release ? KEYEVENTF_KEYUP : 0;
		return SendInput(1, &input, static_cast<int>(sizeof(input))) == 1;
	}

	void ReleaseKey(Session& s)
	{
		if (s.heldKey && SendKey(s.heldKey, true))
			s.heldKey = 0;
	}

	void StopAuto(Session& s)
	{
		if (s.automatic.Active())
			HydraHookEngineLogInfo("Locksmith auto mode canceled");
		s.automatic.Stop();
		s.confirmation = {};
		s.confirmedDimPlates = 0;
		s.autoRequest.reset();
		s.resumeRequested = false;
		ReleaseKey(s);
	}

	bool CloseGraphics(Session& s, std::chrono::milliseconds timeout = 1500ms)
	{
		StopAuto(s);
		s.ClearView();
		s.keyCount = 0;
		s.focused = false;
		s.initialized = false;
		s.readbackLogged = false;
		const bool clearedOverlay = s.overlay.Close(timeout);
		std::unique_lock poll(s.capturePoll, std::try_to_lock);
		const bool clearedCapture = poll.owns_lock() &&
			SUCCEEDED(HydraHookD3D12ReadbackDestroy(&s.capture, static_cast<DWORD>(timeout.count())));
		if (!clearedOverlay || !clearedCapture)
			return false;
		s.chain.Reset();
		s.queue.Reset();
		s.usingRuntimeQueue = false;
		return true;
	}

	bool KeyDown(int key)
	{
		return (GetAsyncKeyState(key) & 0x8000) != 0;
	}

	unsigned LockKeysDown(char heldKey)
	{
		unsigned down = 0;
		for (unsigned i = 0; i < std::size(LockKeys); ++i)
			if (LockKeys[i] != heldKey && KeyDown(LockKeys[i]))
				down |= 1u << i;
		return down;
	}

	void QueueKey(Session& s, char key, Clock::time_point time)
	{
		if (s.keyCount == s.keys.size())
		{
			s.keyCount = 0;
			key = '\0';
		}
		s.keys[s.keyCount++] = {key, time};
	}

	void SampleKeys(Session& s)
	{
		const bool focused = GetForegroundWindow() == s.window;
		const unsigned down = focused ? LockKeysDown(s.heldKey) : 0;
		const auto now = Clock::now();
		const bool resume = focused && KeyDown(VK_F7);
		const bool hotkey = focused && (resume || KeyDown(VK_F8)) && KeyDown(VK_CONTROL) && KeyDown(VK_SHIFT);
		if (focused && s.focused)
		{
			if (hotkey && !s.hotkeyDown)
			{
				if (s.automatic.Active() || s.autoRequest)
					StopAuto(s);
				else if (s.view && (resume || s.view->hint) && now - s.hintTime < 500ms &&
					s.confirmation.Press(s.view->allIconsDim, resume, now))
				{
					s.confirmedDimPlates = s.view->allIconsDim ? s.view->plateCount : 0;
					s.autoRequest = now;
					s.resumeRequested = resume;
				}
			}
			for (unsigned i = 0; i < std::size(LockKeys); ++i)
				if ((down & ~s.keysDown) & (1u << i))
				{
					StopAuto(s);
					QueueKey(s, LockKeys[i], now);
				}
		}
		else if (s.focused)
		{
			StopAuto(s);
			QueueKey(s, '\0', now);
		}
		if (!s.view || !s.view->allIconsDim)
			s.confirmation = {};
		if (s.view)
			s.view->confirmation = s.confirmation.Pending(now);
		s.focused = focused;
		s.keysDown = down;
		s.hotkeyDown = hotkey;
	}

	void AdvanceAuto(Session& s, const locksmith::vision::Reading& reading,
		const std::optional<locksmith::LearningView>& view, Clock::time_point frameTime)
	{
		const auto now = Clock::now();
		if (GetForegroundWindow() != s.window || LockKeysDown(s.heldKey))
		{
			StopAuto(s);
			return;
		}
		const bool ready = !s.heldKey && !s.keysDown && !KeyDown(VK_CONTROL) && !KeyDown(VK_SHIFT) &&
			!KeyDown(VK_MENU) && !KeyDown(VK_LWIN) && !KeyDown(VK_RWIN);
		if (s.autoRequest && !s.resumeRequested && ready && view && view->hint && frameTime >= *s.autoRequest && now - frameTime < 500ms)
		{
			s.autoRequest.reset();
			s.automatic.Start(s.confirmedDimPlates);
			HydraHookEngineLogInfo("Locksmith auto mode started");
		}
		const bool active = s.automatic.Active();
		if (const auto key = s.automatic.Step(reading, view, frameTime, now, ready))
		{
			if (GetForegroundWindow() != s.window || LockKeysDown(0) || !SendKey(*key, false))
			{
				StopAuto(s);
				return;
			}
			s.heldKey = *key;
			s.releaseAt = now + 65ms;
			QueueKey(s, *key, now);
			HydraHookEngineLogInfo("Locksmith auto tapped %c", *key);
		}
		else if (active && !s.automatic.Active() && view && view->canRetryProbes)
			HydraHookEngineLogInfo("Locksmith auto stopped with no new probes. Press R to reset and retry unconfirmed moves");
		else if (active && !s.automatic.Active())
			HydraHookEngineLogInfo(s.automatic.InputLimitReached() ? "Locksmith auto mode reached its input limit" :
				"Locksmith auto mode stopped after the lock reading changed");
	}

	void Work(std::stop_token stop, Session* s)
	{
		try
		{
			wchar_t path[MAX_PATH]{};
			const auto length = GetModuleFileNameW(module, path, MAX_PATH);
			if (length == 0 || length >= MAX_PATH)
				throw std::runtime_error("could not resolve the profile path");
			const auto directory = std::filesystem::path(path).parent_path();
			const auto profile = directory / L"Locksmith-profile.txt";
			std::optional<locksmith::Guidance> guidance;
			if (std::filesystem::exists(profile))
			{
				std::ifstream input(profile);
				if (!input)
					throw std::runtime_error("could not open Locksmith-profile.txt");
				guidance.emplace(locksmith::ReadPuzzle(input));
			}
			locksmith::Learner learner;
			const bool allowRuntimeQueue = std::filesystem::exists(directory / L"Locksmith-allow-runtime-queue.txt");
			{
				std::lock_guard lock(gate);
				s->allowRuntimeQueue = allowRuntimeQueue;
			}
			HydraHookEngineLogInfo(guidance ? "Locksmith profile loaded" : "Locksmith learning move effects");

			std::uint64_t lastGeneration = 0;
			std::vector<std::uint8_t> rgb;
			while (!stop.stop_requested())
			{
				overlayStats.MaybeLog();
				ReadbackFrame frame;
				Clock::time_point frameTime;
				std::array<KeyEvent, 8> events{};
				std::size_t eventCount = 0;
				std::uint64_t generation = 0;
				HRESULT status = S_FALSE;
				{
					std::unique_lock lock(gate);
					const auto now = Clock::now();
					if (s->autoRequest && now - *s->autoRequest > 1s)
						StopAuto(*s);
					if ((s->automatic.Active() || s->autoRequest) && GetForegroundWindow() != s->window)
						StopAuto(*s);
					if (s->automatic.Active())
					{
						s->automatic.Expire(now);
						if (!s->automatic.Active())
							HydraHookEngineLogInfo("Locksmith auto mode stopped while waiting for a move confirmation");
					}
					if (s->heldKey && (!s->automatic.Active() || now >= s->releaseAt))
						ReleaseKey(*s);
					if (s->drainingResize)
						s->drainingResize = !CloseGraphics(*s, 0ms);
					if (s->drainingQueue)
						s->drainingQueue = !CloseGraphics(*s, 0ms);
					if (!s->failed && !s->resizeChain && !s->drainingQueue && s->chain)
					{
						if (!s->initialized)
						{
							DXGI_SWAP_CHAIN_DESC1 desc{};
							if (FAILED(s->chain->GetDesc1(&desc)) || desc.Width != locksmith::vision::CalibratedWidth ||
								desc.Height != locksmith::vision::CalibratedHeight)
							{
								s->chain.Reset();
								s->queue.Reset();
								continue;
							}
							ComPtr<ID3D12Resource> buffer;
							status = s->chain->GetBuffer(s->chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
							if (SUCCEEDED(status))
							{
								const auto sourceDesc = buffer->GetDesc();
								constexpr auto region = locksmith::vision::RecognitionRegion;
								constexpr RECT rect{region.x, region.y, region.x + region.width, region.y + region.height};
								status = HydraHookD3D12ReadbackCreateRegion(s->queue.Get(), &sourceDesc, &rect, &s->capture);
							}
							if (FAILED(status) || !s->overlay.Initialize(*s->chain.Get(), *s->queue.Get()))
							{
								s->failed = true;
								HydraHookEngineLogError("Locksmith could not initialize capture and overlay (0x%08X)",
									static_cast<unsigned>(status));
								continue;
							}
							s->captureCadence = {};
							s->initialized = true;
							HydraHookEngineLogInfo("Locksmith D3D12 capture and overlay initialized");
						}
						generation = s->generation;
						{
							// Keep the handle alive while copying CPU pixels without
							// holding the overlay's session gate.
							std::lock_guard poll(s->capturePoll);
							lock.unlock();
							status = HydraHookD3D12ReadbackTryReadLatest(s->capture, &frame);
						}
						lock.lock();
						if (generation != s->generation || !s->initialized)
							continue;
						if (status == S_OK)
						{
							// MSVC steady_clock uses the same QPC epoch. Convert the
							// submission counter directly without resampling either clock.
							LARGE_INTEGER frequency{};
							QueryPerformanceFrequency(&frequency);
							const auto seconds = std::chrono::seconds(frame.TimestampQpc / frequency.QuadPart);
							const auto fraction = std::chrono::duration<double>(
								static_cast<double>(frame.TimestampQpc % frequency.QuadPart) / static_cast<double>(frequency.QuadPart));
							frameTime = Clock::time_point(seconds + std::chrono::duration_cast<Clock::duration>(fraction));
							while (eventCount < s->keyCount && s->keys[eventCount].time <= frameTime)
							{
								events[eventCount] = s->keys[eventCount];
								++eventCount;
							}
							if (eventCount > 0)
							{
								std::move(s->keys.begin() + eventCount, s->keys.begin() + s->keyCount, s->keys.begin());
								s->keyCount -= eventCount;
							}
						}
					}
				}
				if (FAILED(status))
				{
					std::lock_guard lock(gate);
					StopAuto(*s);
					s->ClearView();
					s->failed = true;
					HydraHookEngineLogError("Locksmith readback failed (0x%08X)", static_cast<unsigned>(status));
					continue;
				}
				if (status == S_OK)
				{
					if (generation != lastGeneration)
					{
						if (guidance)
							guidance->Reset();
						else
							learner.Reset();
						lastGeneration = generation;
					}
					ToRgb8(frame, rgb);
					constexpr auto region = locksmith::vision::RecognitionRegion;
					const auto reading = locksmith::vision::ReadLock(
						{frame.Width, frame.Height, frame.Width * 3, rgb, region.x, region.y});
					std::optional<locksmith::PickBreak> broken;
					bool replacingPick = false;
					{
						std::lock_guard lock(gate);
						if (generation == s->generation && !s->failed)
						{
							if (s->autoRequest && frameTime >= *s->autoRequest &&
								locksmith::AutoConfirmation::Mismatch(reading, s->confirmedDimPlates))
								StopAuto(*s);
							else if (s->resumeRequested && s->autoRequest && frameTime >= *s->autoRequest &&
								reading.status == locksmith::vision::Status::Recognized && reading.selected)
							{
								s->resumeRequested = false;
								if (!guidance && learner.Resume(reading.positions.size()))
									HydraHookEngineLogInfo("Locksmith restored the previous lock model");
								else
								{
									s->autoRequest.reset();
									HydraHookEngineLogInfo("Locksmith has no saved model for this plate count");
								}
							}
							broken = s->automatic.ObservePick(reading, frameTime);
							replacingPick = s->automatic.ReplacingPick(frameTime);
							if (broken)
								HydraHookEngineLogInfo("Locksmith detected a pick break on plate %zu, %c; %s",
									broken->plate + 1, broken->key, s->automatic.Active() ? "waiting for a replacement" : "auto recovery limit reached");
						}
					}
					std::optional<locksmith::LearningView> view;
					if (guidance)
					{
						if (const auto hint = guidance->Observe(reading, stop, replacingPick))
							view = locksmith::LearningView{.hint = hint, .plateCount = reading.positions.size(),
								.expectedMove = guidance->ExpectedMove(reading.positions)};
					}
					else
					{
						for (std::size_t i = 0; i < eventCount; ++i)
							learner.Key(events[i].key, events[i].time);
						if (broken)
							learner.PickBroke(*broken);
						view = learner.Observe(reading, frameTime, stop, replacingPick);
					}
					std::lock_guard lock(gate);
					if (generation == s->generation && !s->failed)
					{
						if (!s->readbackLogged)
						{
							s->readbackLogged = true;
							HydraHookEngineLogInfo("Locksmith read back %ux%u DXGI format %u (%s queue)", frame.Width, frame.Height,
								static_cast<unsigned>(frame.Format), s->usingRuntimeQueue ? "runtime compatibility" : "verified presentation");
						}
						if (!stop.stop_requested() && (s->automatic.Active() || s->autoRequest))
							AdvanceAuto(*s, reading, view, frameTime);
						s->captureCadence.Observe(frameTime,
							reading.status == locksmith::vision::Status::Recognized || s->automatic.Active());
						if (view && view->learned != s->effectCount)
						{
							s->effectCount = view->learned;
							HydraHookEngineLogInfo("Locksmith measured effects: %zu/%zu", s->effectCount, view->plateCount * 2);
						}
						if (view && view->searchFailure && !view->failedModel.empty() &&
							(!s->view || s->view->searchFailure != view->searchFailure || s->view->failedModel != view->failedModel))
						{
							HydraHookEngineLogInfo("Locksmith search: %s (%s)",
								*view->searchFailure == locksmith::SolveStatus::BudgetExceeded ? "limit reached" :
								*view->searchFailure == locksmith::SolveStatus::Unsolvable ? "no route" : "invalid result",
								view->failedModel.c_str());
						}
						if (view && view->hint && (!s->view || s->view->hint != view->hint || s->view->plateCount != view->plateCount))
						{
							const auto& hint = *view->hint;
							if (hint.remaining > 0)
								HydraHookEngineLogInfo("Locksmith next plate %zu, %c, %zu moves left (selected %zu)",
									hint.plate + 1, hint.key, hint.remaining, hint.selected + 1);
							else
								HydraHookEngineLogInfo("Locksmith learning %zu/%zu effects, plate %zu, %c (selected %zu)",
									view->learned, view->plateCount * 2, hint.plate + 1, hint.key, hint.selected + 1);
						}
						if (!view || !reading.allIconsDim || !s->view || view->plateCount != s->view->plateCount)
							s->confirmation = {};
						if (view)
						{
							view->allIconsDim = reading.allIconsDim;
							view->confirmation = s->confirmation.Pending(Clock::now());
						}
						s->display.Observe(reading, view, frameTime, broken.has_value(), s->automatic.ReplacingPick(frameTime));
						s->view = view;
						s->hintTime = frameTime;
					}
				}
				else
					std::this_thread::sleep_for(5ms);
			}
		}
		catch (const std::exception& error)
		{
			std::lock_guard lock(gate);
			StopAuto(*s);
			s->failed = true;
			s->ClearView();
			HydraHookEngineLogError("Locksmith worker failed: %s", error.what());
		}
	}

	void PrePresent(IDXGISwapChain* chain, UINT, UINT flags, PHYDRAHOOK_EVT_PRE_EXTENSION)
	{
		if (flags & DXGI_PRESENT_TEST)
			return;
		std::unique_lock lock(gate, std::try_to_lock);
		if (!lock.owns_lock())
			return overlayStats.Record(OverlayDrawResult::WorkerBusy);
		if (!session || session->resizeChain || session->drainingQueue || session->failed)
			return overlayStats.Record(OverlayDrawResult::Inactive);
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
				queue.Attach(HydraHookEngineGetVerifiedD3D12CommandQueue(chain));
			if (!queue && s.allowRuntimeQueue && !s.runtimeQueueChanged)
			{
				queue.Attach(HydraHookEngineGetD3D12CommandQueue(chain));
				s.usingRuntimeQueue = queue != nullptr;
				if (s.usingRuntimeQueue)
					HydraHookEngineLogInfo("Locksmith is using the unverified runtime queue compatibility option");
			}
			if (!queue && !s.missingQueueLogged)
			{
				HydraHookEngineLogInfo("Locksmith is waiting for a verified presentation queue");
				s.missingQueueLogged = true;
			}
			if (queue)
			{
				s.window = window;
				s.chain = std::move(candidate);
				s.queue = std::move(queue);
			}
			return overlayStats.Record(s.queue ? OverlayDrawResult::Inactive : OverlayDrawResult::QueueUnavailable);
		}
		if (!s.initialized || static_cast<IDXGISwapChain*>(s.chain.Get()) != chain)
			return overlayStats.Record(OverlayDrawResult::Inactive);
		ComPtr<ID3D12CommandQueue> observed;
		if (FAILED(chain->GetDevice(IID_PPV_ARGS(&observed))))
			observed.Attach(HydraHookEngineGetVerifiedD3D12CommandQueue(chain));
		if (s.usingRuntimeQueue)
		{
			if (observed.Get() == s.queue.Get())
			{
				s.usingRuntimeQueue = false;
				HydraHookEngineLogInfo("Locksmith verified its presentation queue");
			}
			else
			{
				if (!observed)
					observed.Attach(HydraHookEngineGetD3D12CommandQueue(chain));
				if (observed.Get() != s.queue.Get())
				{
					StopAuto(s);
					s.ClearView();
					s.runtimeQueueChanged = true;
					s.drainingQueue = true;
					++s.generation;
					HydraHookEngineLogInfo("Locksmith stopped compatibility capture after the observed queue changed");
					return overlayStats.Record(OverlayDrawResult::QueueUnavailable);
				}
			}
		}
		else if (observed.Get() != s.queue.Get())
			return overlayStats.Record(OverlayDrawResult::QueueUnavailable);
		SampleKeys(s);
		const auto now = Clock::now();
		if (s.captureCadence.Due(now))
		{
			ComPtr<ID3D12Resource> buffer;
			auto hr = s.chain->GetBuffer(s.chain->GetCurrentBackBufferIndex(), IID_PPV_ARGS(&buffer));
			if (SUCCEEDED(hr))
				hr = HydraHookD3D12ReadbackTrySubmit(s.capture, buffer.Get(), observed.Get());
			if (FAILED(hr))
			{
				StopAuto(s);
				s.failed = true;
				s.ClearView();
				return overlayStats.Record(OverlayDrawResult::GraphicsError);
			}
			if (hr == S_OK)
				s.captureCadence.Submitted(now);
		}
		if (const auto* progress = s.display.Visible(Clock::now()))
			overlayStats.Record(s.overlay.Draw(*s.chain.Get(), *progress, s.view, s.automatic.Active()));
		else
			overlayStats.Record(OverlayDrawResult::Hidden);
	}

	void PreResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_PRE_EXTENSION extension)
	{
		std::lock_guard lock(gate);
		if (!session || static_cast<IDXGISwapChain*>(session->chain.Get()) != chain)
			return;
		if (!session->resizeChain)
		{
			session->resizeChain = chain;
			++session->generation;
		}
		session->drainingResize = !CloseGraphics(*session);
		if (session->drainingResize)
			HydraHookEngineDeferD3D12Resize(extension);
	}

	void PostResize(IDXGISwapChain* chain, UINT, UINT, UINT, DXGI_FORMAT, UINT, PHYDRAHOOK_EVT_POST_EXTENSION)
	{
		std::lock_guard lock(gate);
		if (session && session->resizeChain == chain)
			session->resizeChain = nullptr;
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
		const bool startup = DetourRestoreAfterWith() != FALSE;
		module = instance;
		HYDRAHOOK_ENGINE_CONFIG config;
		HYDRAHOOK_ENGINE_CONFIG_INIT(&config);
		config.Direct3D.HookDirect3D12 = TRUE;
		config.EvtHydraHookGameHooked = GameHooked;
		config.EvtHydraHookGamePreUnhook = PreUnhook;
		config.EvtHydraHookGamePostUnhook = PostUnhook;
		config.Shutdown.DisableThreadQuitMonitoring = startup;
		(void)HydraHookEngineCreate(instance, &config, nullptr);
	}
	else if (reason == DLL_PROCESS_DETACH)
	{
		(void)HydraHookEngineDestroy(instance);
	}
	return TRUE;
}
