#define WIN32_LEAN_AND_MEAN
#include <Windows.h>
#include <detours/detours.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <string_view>

int wmain(int argc, wchar_t** argv)
{
	const bool locksmith = argc > 1 && std::wstring_view(argv[1]) == L"--locksmith";
	if (locksmith)
	{
		++argv;
		--argc;
	}
	if (argc < 2 || argc > 3)
	{
		std::fputs("Usage: HydraHook-LaunchCaptureProbe [--locksmith] <G1R-Win64-Shipping.exe> [game arguments]\n", stderr);
		return 1;
	}

	const auto game = std::filesystem::absolute(argv[1]);
	if (_wcsicmp(game.filename().c_str(), L"G1R-Win64-Shipping.exe") != 0)
	{
		std::fputs("Expected the Gothic 1 Remake executable\n", stderr);
		return 1;
	}

	wchar_t launcher[MAX_PATH]{};
	const DWORD length = GetModuleFileNameW(nullptr, launcher, MAX_PATH);
	if (length == 0 || length >= MAX_PATH)
		return 1;
	const auto probe = std::filesystem::path(launcher).parent_path() /
		(locksmith ? L"HydraHook-Locksmith.dll" : L"HydraHook-D3D12CaptureProbe.dll");
	if (!std::filesystem::is_regular_file(probe))
	{
		std::fputs("Requested DLL is missing beside the launcher\n", stderr);
		return 1;
	}

	auto command = L"\"" + game.wstring() + L"\"";
	if (argc == 3)
	{
		command += L' ';
		command += argv[2];
	}

	STARTUPINFOW startup{};
	startup.cb = sizeof(startup);
	PROCESS_INFORMATION process{};
	const auto library = probe.string();
	if (!DetourCreateProcessWithDllExW(game.c_str(), command.data(), nullptr, nullptr, FALSE,
		0, nullptr, game.parent_path().c_str(), &startup, &process, library.c_str(), nullptr))
	{
		std::fprintf(stderr, "Could not start the game with the capture probe (%lu)\n", GetLastError());
		return 1;
	}

	std::printf("Game process ID: %lu\n", process.dwProcessId);
	std::fflush(stdout);
	CloseHandle(process.hThread);
	WaitForSingleObject(process.hProcess, INFINITE);
	CloseHandle(process.hProcess);
	return 0;
}
