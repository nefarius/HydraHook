#pragma once

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <mutex>
#include <new>
#include <string>
#include <unordered_map>

// Only raw keyboard and mouse devices belong to the controls. Preserve HID
// input (including controllers) and all window, focus and capture messages.
inline bool IsOverlayInput(UINT message, LPARAM param)
{
	if (message == WM_INPUT)
	{
		RAWINPUTHEADER header{};
		UINT size = sizeof(header);
		return ::GetRawInputData(reinterpret_cast<HRAWINPUT>(param), RID_HEADER, &header, &size,
			sizeof(header)) == sizeof(header) && (header.dwType == RIM_TYPEKEYBOARD || header.dwType == RIM_TYPEMOUSE);
	}
	return (message >= WM_KEYFIRST && message <= WM_KEYLAST) ||
		(message >= WM_MOUSEFIRST && message <= WM_MOUSELAST);
}

inline int OverlayButton(UINT msg, WPARAM wParam, bool* down)
{
	*down = false;
	switch (msg)
	{
	case WM_LBUTTONDOWN: case WM_LBUTTONDBLCLK: *down = true; return 0;
	case WM_LBUTTONUP: return 0;
	case WM_RBUTTONDOWN: case WM_RBUTTONDBLCLK: *down = true; return 1;
	case WM_RBUTTONUP: return 1;
	case WM_MBUTTONDOWN: case WM_MBUTTONDBLCLK: *down = true; return 2;
	case WM_MBUTTONUP: return 2;
	case WM_XBUTTONDOWN: case WM_XBUTTONDBLCLK:
		*down = true;
		return GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4;
	case WM_XBUTTONUP:
		return GET_XBUTTON_WPARAM(wParam) == XBUTTON1 ? 3 : 4;
	default:
		return -1;
	}
}

// Preserve scan codes and distinguish extended keys (e.g. keypad Enter).
class DeferredKeyReleases
{
	std::atomic<uint32_t> releases_[512]{};
	std::atomic<bool> pending_{};

public:
	void Queue(WPARAM key, LPARAM flags)
	{
		if (key >= 256)
			return;
		releases_[key + ((flags & (1L << 24)) ? 256 : 0)].store(static_cast<uint32_t>(flags) | 0xC0000000u);
		pending_.store(true);
	}

	template<typename Deliver>
	void Drain(Deliver deliver)
	{
		if (!pending_.exchange(false))
			return;
		for (unsigned i = 0; i < 512; ++i)
			if (auto flags = releases_[i].exchange(0))
				deliver(i % 256, static_cast<LPARAM>(flags));
	}
};

// A window-thread close invalidates decisions from frames already in flight.
// Keep the epoch and flags together so a stale frame cannot retake input.
class OverlayInputState
{
	static constexpr uint64_t Accept = 1, Exclusive = 2, Closing = 4, Epoch = 8;
	std::atomic<uint64_t> state_{};

public:
	uint64_t Snapshot() const { return state_.load(); }
	bool Accepts() const { return (Snapshot() & Accept) != 0; }
	bool OwnsInput() const { return (Snapshot() & Exclusive) != 0; }
	static bool CloseRequested(uint64_t snapshot) { return (snapshot & Closing) != 0; }

	void Close()
	{
		auto old = Snapshot();
		while (!state_.compare_exchange_weak(old, ((old & ~(Epoch - 1)) + Epoch) | Closing)) {}
	}

	// True when the caller must deliver a release to the window.
	bool Publish(uint64_t snapshot, bool accept, bool exclusive)
	{
		const auto flags = accept ? Accept | (exclusive ? Exclusive : 0) : 0;
		const auto next = (snapshot & ~(Epoch - 1)) | flags;
		const bool release = CloseRequested(snapshot) || ((snapshot & Accept) && !accept);
		return state_.compare_exchange_strong(snapshot, next) && release;
	}
};

// Track legacy and raw presses separately. Focus changes do not imply a
// release. A new legacy down (without the repeat bit) establishes a new owner.
class OverlayKeyOwnership
{
	enum Owner : uint8_t { Unknown, Game, Overlay };
	using Slot = std::atomic<Owner>;
	Slot keys_[256]{}, buttons_[5]{};
	struct RawDevice
	{
		Slot keys[512]{}, buttons[5]{};
	};
	std::mutex devicesMutex_;
	std::unordered_map<HANDLE, RawDevice> devices_;

	static bool Press(Slot& slot, bool exclusive, bool repeat)
	{
		if (!repeat)
			slot.store(exclusive ? Overlay : Game);
		else if (slot.load() == Unknown)
			slot.store(Game);
		return exclusive || slot.load() == Overlay;
	}

	static bool Release(Slot& slot)
	{
		const auto owner = slot.exchange(Unknown);
		// The press may predate hook installation. Only suppress known panel releases.
		return owner == Overlay;
	}

public:
	bool FilterRaw(const RAWINPUT& input, bool exclusive)
	{
		if (input.header.dwType != RIM_TYPEKEYBOARD && input.header.dwType != RIM_TYPEMOUSE)
			return false;
		if (input.header.dwType == RIM_TYPEMOUSE && !input.data.mouse.usButtonFlags)
			return exclusive;
		std::lock_guard<std::mutex> lock(devicesMutex_);
		RawDevice* tracked{};
		try
		{
			tracked = &devices_[input.header.hDevice];
		}
		catch (const std::bad_alloc&)
		{
			return exclusive;
		}
		auto& device = *tracked;
		if (input.header.dwType == RIM_TYPEKEYBOARD)
		{
			const auto& key = input.data.keyboard;
			if (key.VKey >= 256)
				return exclusive;
			auto& owner = device.keys[key.VKey + ((key.Flags & RI_KEY_E0) ? 256 : 0)];
			return (key.Flags & RI_KEY_BREAK) ? Release(owner) : Press(owner, exclusive, owner.load() != Unknown);
		}
		// WM_INPUT is indivisible. A game-owned release takes precedence
		// over motion or another button change in the same mouse report.
		const auto flags = input.data.mouse.usButtonFlags;
		bool forwardRelease = false, suppress = exclusive;
		for (unsigned i = 0; i < 5; ++i)
		{
			if (flags & (RI_MOUSE_BUTTON_1_UP << (2 * i)))
			{
				const bool owned = Release(device.buttons[i]);
				forwardRelease |= !owned;
				suppress |= owned;
			}
		}
		const bool consumed = suppress && !forwardRelease;
		// All downs in this report go to the same recipient as its ups.
		for (unsigned i = 0; i < 5; ++i)
			if (flags & (RI_MOUSE_BUTTON_1_DOWN << (2 * i)))
				Press(device.buttons[i], consumed, false);
		return consumed;
	}

	bool Filter(UINT msg, WPARAM key, LPARAM param, bool exclusive, bool* shortcut = nullptr)
	{
		if (msg == WM_INPUT_DEVICE_CHANGE && key == GIDC_REMOVAL)
		{
			std::lock_guard<std::mutex> lock(devicesMutex_);
			devices_.erase(reinterpret_cast<HANDLE>(param));
			return false;
		}
		if (msg == WM_INPUT)
		{
			RAWINPUT input{};
			UINT size = sizeof(input);
			const auto copied = ::GetRawInputData(reinterpret_cast<HRAWINPUT>(param), RID_INPUT,
				&input, &size, sizeof(RAWINPUTHEADER));
			if (copied == UINT(-1) || copied < sizeof(RAWINPUTHEADER))
				return exclusive && IsOverlayInput(msg, param);
			if (shortcut && input.header.dwType == RIM_TYPEKEYBOARD)
				*shortcut = input.data.keyboard.VKey == VK_F12 && !(input.data.keyboard.Flags & RI_KEY_BREAK);
			return FilterRaw(input, exclusive);
		}
		if (shortcut)
			*shortcut = msg == WM_KEYDOWN && key == VK_F12 && !(param & (1L << 30));
		if (key < 256)
		{
			if (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN)
				return Press(keys_[key], exclusive, (param & (1L << 30)) != 0);
			if (msg == WM_KEYUP || msg == WM_SYSKEYUP)
				return Release(keys_[key]);
		}
		bool down{};
		const int button = OverlayButton(msg, key, &down);
		if (button >= 0)
			return down ? Press(buttons_[button], exclusive, false) : Release(buttons_[button]);
		return exclusive && IsOverlayInput(msg, param);
	}
};

// Per-window WNDPROC hook manager (Win32 only, no ImGui dependency, C++14 compatible).
//
// Installs a dispatcher through SetWindowLongPtrW. SetWindowSubclass is not used: it must
// run on the window's owning thread, and render callbacks usually run elsewhere. The previous
// WNDPROC is kept per window and called with CallWindowProcW.
//
// The mutex is never held while a message handler or the original WNDPROC runs, so a handler
// can re-enter Hook/Unhook/UnhookAll. Retired entries stay in the map. A dispatch that user32
// has already called can still be before its in-flight increment, and erasing there would
// forward through DefWindowProcW. WM_DESTROY and WM_NCDESTROY always reach the original.
//
// The module that contains DispatchProc is pinned with GET_MODULE_HANDLE_EX_FLAG_PIN before
// that procedure is installed. A later FreeLibrary does not unmap it. If another party
// subclasses the window after us, the dispatcher stays in the chain as a pass-through
// (restoring would drop their hook).
class WindowProcHook
{
public:
	using MessageHandler = LRESULT(*)(HWND, UINT, WPARAM, LPARAM);
	// Variant that receives the pointer given to SetMessageHandler, so a handler can reach its
	// owner without a global. The pointer is not owned or validated. Replacing the handler does
	// not wait for calls that already started with the old pointer: keep it valid until those
	// calls have returned. A successful UnhookAll() before replacing (or freeing) is one way to
	// guarantee that.
	// Set consumed for messages whose documented handled result is zero.
	using MessageHandlerEx = LRESULT(*)(void*, HWND, UINT, WPARAM, LPARAM, bool& consumed);
	using ErrorLogger = void(*)(const char*);

	static WindowProcHook& Instance()
	{
		static WindowProcHook instance;
		return instance;
	}

	void SetMessageHandler(MessageHandler handler)
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		messageHandler_ = handler;
		messageHandlerEx_ = nullptr;
		userData_ = nullptr;
	}

	// Replaces any handler set before. Passing a null handler clears the user data too.
	void SetMessageHandler(MessageHandlerEx handler, void* userData)
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		messageHandler_ = nullptr;
		messageHandlerEx_ = handler;
		userData_ = handler != nullptr ? userData : nullptr;
	}

	void SetErrorLogger(ErrorLogger logger)
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		errorLogger_ = logger;
	}

	// Test hook. Runs at the start of DispatchProc, before the in-flight count is incremented.
	using BeforeDispatch = void (*)(UINT msg);
	void SetBeforeDispatch(BeforeDispatch gate)
	{
		beforeDispatch_.store(gate, std::memory_order_release);
	}

	// Returns true when the window is hooked after the call (idempotent).
	// Returns false while UnhookAll is still removing hooks; the caller can retry.
	bool Hook(HWND hWnd)
	{
		if (hWnd == nullptr || !::IsWindow(hWnd))
		{
			LogError("WindowProcHook: invalid window handle");
			return false;
		}

		DWORD pid = 0;
		::GetWindowThreadProcessId(hWnd, &pid);
		if (pid != ::GetCurrentProcessId())
		{
			LogError("WindowProcHook: window belongs to another process");
			return false;
		}

		std::string error;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			if (removing_)
			{
				error = "WindowProcHook: hook rejected while removal is in progress";
			}
			else
			{
				const auto it = windows_.find(hWnd);
				Entry* existing = nullptr;
				if (it != windows_.end())
				{
					if (!it->second.retired && !it->second.passthrough)
						return true;
					if (it->second.passthrough || it->second.inFlight.load(std::memory_order_acquire) != 0)
						error = "WindowProcHook: hook rejected while a previous hook is still winding down";
					else
						existing = &it->second;
				}
				if (error.empty())
				{
					// Pin before the dispatcher is reachable. A failed pin leaves the window unchanged.
					if (!PinLocked())
					{
						error = "WindowProcHook: failed to pin the module; hook was not installed";
					}
					else
					{
						::SetLastError(0);
						const LONG_PTR current = ::GetWindowLongPtrW(hWnd, GWLP_WNDPROC);
						if (current == 0 && ::GetLastError() != 0)
						{
							char buf[96];
							std::snprintf(buf, sizeof(buf), "WindowProcHook: GetWindowLongPtrW failed (error %lu)", ::GetLastError());
							error = buf;
						}
						else if (current == reinterpret_cast<LONG_PTR>(&DispatchProc))
						{
							error = "WindowProcHook: window already carries the dispatcher without a tracked original";
						}
						else
						{
							const bool inserted = existing == nullptr;
							const WNDPROC previousOriginal = existing != nullptr ? existing->original : nullptr;
							// Publish the original before swapping, so a dispatch that arrives as part of
							// SetWindowLongPtrW can still forward. A new map insert happens first: if it throws,
							// the window procedure has not changed.
							if (inserted)
							{
								windows_.try_emplace(hWnd);
								windows_.find(hWnd)->second.original = reinterpret_cast<WNDPROC>(current);
							}
							else
							{
								existing->original = reinterpret_cast<WNDPROC>(current);
								existing->passthrough = false;
								existing->retired = false;
							}

							::SetLastError(0);
							const LONG_PTR prev = ::SetWindowLongPtrW(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&DispatchProc));
							auto placed = windows_.find(hWnd);
							if (prev == 0 && ::GetLastError() != 0)
							{
								if (inserted && placed != windows_.end() && placed->second.inFlight.load(std::memory_order_acquire) == 0)
									windows_.erase(placed);
								else if (placed != windows_.end())
								{
									placed->second.original = previousOriginal;
									placed->second.retired = true;
								}
								char buf[96];
								std::snprintf(buf, sizeof(buf), "WindowProcHook: SetWindowLongPtrW failed (error %lu)", ::GetLastError());
								error = buf;
							}
							else if (placed != windows_.end())
							{
								placed->second.original = reinterpret_cast<WNDPROC>(prev);
								placed->second.retired = false;
								placed->second.passthrough = false;
								dispatchEnabled_ = true;
								return true;
							}
						}
					}
				}
			}
		}

		LogError(error.c_str());
		return false;
	}

	// Restores the original procedure when the dispatcher is still the current one.
	// Returns false when the window was not hooked, another subclass is on top, or the restore call fails.
	bool Unhook(HWND hWnd)
	{
		std::string error;
		bool restored = false;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			const auto it = windows_.find(hWnd);
			if (it == windows_.end() || it->second.retired)
				return false;

			restored = RetireLocked(hWnd, it->second, &error);
		}

		if (!error.empty())
			LogError(error.c_str());
		return restored;
	}

	// Disables handlers, restores every window we are still on top of, and waits up to
	// drainTimeoutMs until in-flight message handlers have finished. Original window procedures
	// are not waited on: a host WNDPROC may trigger unhook (for example via PostQuitMessage) and
	// wait for this call to return. The wait is skipped when the caller is itself inside a message
	// handler (it would wait for itself). Returns false when the wait was skipped or timed out.
	bool UnhookAll(DWORD drainTimeoutMs = 1000)
	{
		std::string error;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			removing_ = true;
			dispatchEnabled_ = false;
			for (auto& kv : windows_)
			{
				if (kv.second.retired)
					continue;
				if (!::IsWindow(kv.first))
				{
					kv.second.retired = true;
					continue;
				}
				std::string one;
				RetireLocked(kv.first, kv.second, &one);
				if (!one.empty())
				{
					if (!error.empty())
						error += '\n';
					error += one;
				}
			}
		}

		bool drained = HandlerDepth() == 0;
		if (drained && inHandler_.load() != 0)
		{
			const ULONGLONG deadline = ::GetTickCount64() + drainTimeoutMs;
			while (inHandler_.load() != 0)
			{
				if (::GetTickCount64() >= deadline)
				{
					drained = false;
					break;
				}
				::Sleep(1);
			}
		}

		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			removing_ = false;
		}

		if (!error.empty())
			LogError(error.c_str());
		return drained;
	}

	bool IsHooked(HWND hWnd)
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		const auto it = windows_.find(hWnd);
		return it != windows_.end() && !it->second.passthrough && !it->second.retired;
	}

	// Live and pass-through windows. Retired entries stay in the map and are not counted.
	size_t HookedCount()
	{
		std::lock_guard<std::recursive_mutex> lock(mutex_);
		size_t count = 0;
		for (const auto& kv : windows_)
		{
			if (!kv.second.retired)
				++count;
		}
		return count;
	}

private:
	enum class RestoreResult
	{
		Restored,
		BlockedBySubclass,
		Failed
	};

	struct Entry
	{
		WNDPROC original = nullptr;
		std::atomic<uint32_t> inFlight{0};
		bool passthrough = false;
		bool retired = false;
	};

	WindowProcHook() = default;

	static uint32_t& HandlerDepth()
	{
		static thread_local uint32_t depth = 0;
		return depth;
	}

	// Tracks an in-flight MessageHandler invocation across normal return and exceptions.
	// Released before forwarding to the original WNDPROC so a host procedure can unhook safely.
	struct HandlerGuard
	{
		explicit HandlerGuard(std::atomic<uint32_t>& counter) : counter_(counter) {}

		void arm()
		{
			++counter_;
			armed_ = true;
		}

		void enterDepth()
		{
			++HandlerDepth();
			depthEntered_ = true;
		}

		void leave()
		{
			if (depthEntered_)
			{
				--HandlerDepth();
				depthEntered_ = false;
			}
			if (armed_)
			{
				--counter_;
				armed_ = false;
			}
		}

		~HandlerGuard()
		{
			leave();
		}

		HandlerGuard(const HandlerGuard&) = delete;
		HandlerGuard& operator=(const HandlerGuard&) = delete;

	private:
		std::atomic<uint32_t>& counter_;
		bool armed_ = false;
		bool depthEntered_ = false;
	};

	// Decrements the per-window in-flight counter on every exit, including when logging throws.
	struct DispatchExit
	{
		Entry* entry = nullptr;

		~DispatchExit()
		{
			if (entry)
				entry->inFlight.fetch_sub(1, std::memory_order_acq_rel);
		}
	};

	static RestoreResult RestoreLocked(HWND hWnd, const Entry& entry, DWORD* winError)
	{
		if (winError != nullptr)
			*winError = 0;
		const LONG_PTR current = ::GetWindowLongPtrW(hWnd, GWLP_WNDPROC);
		if (current != reinterpret_cast<LONG_PTR>(&DispatchProc))
			return RestoreResult::BlockedBySubclass;

		::SetLastError(0);
		const LONG_PTR previous = ::SetWindowLongPtrW(hWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(entry.original));
		if (previous == 0 && ::GetLastError() != 0)
		{
			if (winError != nullptr)
				*winError = ::GetLastError();
			return RestoreResult::Failed;
		}
		return RestoreResult::Restored;
	}

	// Caller holds mutex_. Restored entries stay until no dispatch still needs them.
	bool RetireLocked(HWND hWnd, Entry& entry, std::string* error)
	{
		const RestoreResult result = RestoreLocked(hWnd, entry, nullptr);
		if (result == RestoreResult::Restored)
		{
			entry.retired = true;
			return true;
		}

		// The dispatcher is still reachable. Stop calling the handler, keep the original
		// procedure for forwarding, and keep this module mapped.
		entry.passthrough = true;
		if (!PinLocked() && error != nullptr)
		{
			*error = "WindowProcHook: dispatcher remains installed and pinning the module failed";
			return false;
		}
		if (error != nullptr)
		{
			*error = result == RestoreResult::BlockedBySubclass
				? "WindowProcHook: window was subclassed after us; leaving pass-through in place and pinning the module"
				: "WindowProcHook: SetWindowLongPtrW failed while restoring; dispatcher remains installed and the module is pinned";
		}
		return false;
	}

	// Caller holds mutex_. GET_MODULE_HANDLE_EX_FLAG_PIN keeps DispatchProc mapped for the
	// process lifetime, including after a later FreeLibrary of the extra reference.
	bool PinLocked()
	{
		if (pinned_)
			return true;
		HMODULE module = nullptr;
		if (!::GetModuleHandleExW(
			GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
			reinterpret_cast<LPCWSTR>(&DispatchProc), &module))
			return false;
		pinned_ = true;
		return true;
	}

	void LogError(const char* message)
	{
		if (message == nullptr || message[0] == '\0')
			return;
		ErrorLogger logger;
		{
			std::lock_guard<std::recursive_mutex> lock(mutex_);
			logger = errorLogger_;
		}
		if (logger)
			logger(message);
	}

	static LRESULT CALLBACK DispatchProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
	{
		WindowProcHook& self = Instance();
		if (const BeforeDispatch gate = self.beforeDispatch_.load(std::memory_order_acquire))
			gate(msg);
		DispatchExit exit;
		HandlerGuard handlerGuard(self.inHandler_);

		WNDPROC original = nullptr;
		MessageHandler handler = nullptr;
		MessageHandlerEx handlerEx = nullptr;
		void* userData = nullptr;
		bool found = false;
		char destroyError[160] = {};
		{
			std::lock_guard<std::recursive_mutex> lock(self.mutex_);
			const auto it = self.windows_.find(hWnd);
			if (it != self.windows_.end())
			{
				found = true;
				original = it->second.original;
				it->second.inFlight.fetch_add(1, std::memory_order_acq_rel);
				exit.entry = &it->second;
				const bool destroy = msg == WM_DESTROY || msg == WM_NCDESTROY;
				if (!destroy && self.dispatchEnabled_ && !it->second.passthrough && !it->second.retired)
				{
					handler = self.messageHandler_;
					handlerEx = self.messageHandlerEx_;
					userData = self.userData_;
					if (handler || handlerEx)
						handlerGuard.arm();
				}
				if (destroy)
				{
					DWORD winError = 0;
					const RestoreResult result = RestoreLocked(hWnd, it->second, &winError);
					if (result == RestoreResult::Restored || msg == WM_NCDESTROY)
						it->second.retired = true;
					else
					{
						it->second.passthrough = true;
						if (!self.PinLocked())
						{
							std::snprintf(destroyError, sizeof(destroyError),
								"WindowProcHook: dispatcher remains installed during destruction and pinning the module failed");
						}
					}
					if (result == RestoreResult::Failed)
					{
						std::snprintf(destroyError, sizeof(destroyError),
							"WindowProcHook: SetWindowLongPtrW failed during window destruction (error %lu)", winError);
					}
				}
			}
		}
		if (destroyError[0] != '\0')
		{
			// Logging is best-effort. A throw here must not skip the original procedure,
			// or the host never sees WM_NCDESTROY.
			try
			{
				self.LogError(destroyError);
			}
			catch (...)
			{
			}
		}

		LRESULT result;
		if (!found)
			result = ::DefWindowProcW(hWnd, msg, wParam, lParam);
		else if (handler || handlerEx)
		{
			handlerGuard.enterDepth();
			bool consumed = false;
			const LRESULT handled = handlerEx ? handlerEx(userData, hWnd, msg, wParam, lParam, consumed)
				: handler(hWnd, msg, wParam, lParam);
			handlerGuard.leave();
			result = consumed || handled != 0
				? handled
				: (original ? ::CallWindowProcW(original, hWnd, msg, wParam, lParam)
					: ::DefWindowProcW(hWnd, msg, wParam, lParam));
		}
		else
		{
			result = original ? ::CallWindowProcW(original, hWnd, msg, wParam, lParam)
				: ::DefWindowProcW(hWnd, msg, wParam, lParam);
		}

		return result;
	}

	std::recursive_mutex mutex_;
	std::unordered_map<HWND, Entry> windows_;
	MessageHandler messageHandler_ = nullptr;
	MessageHandlerEx messageHandlerEx_ = nullptr;
	void* userData_ = nullptr;
	ErrorLogger errorLogger_ = nullptr;
	bool dispatchEnabled_ = false;
	bool removing_ = false;
	bool pinned_ = false;
	std::atomic<uint32_t> inHandler_{ 0 };
	std::atomic<BeforeDispatch> beforeDispatch_{ nullptr };
};
