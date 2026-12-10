#include "DxgiCatalog.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#pragma comment(lib, "Wintrust.lib")
#pragma comment(lib, "Crypt32.lib")

namespace hydrahook::dxgi
{
	namespace
	{
		constexpr DWORD MaxCatalogBytes = 1024 * 1024;
		constexpr std::array<char, 8> SectionName{'.', 'h', 'h', 'c', 'a', 't', 0, 0};
		constexpr std::array<std::uint8_t, 4> Magic{'H', 'H', 'Q', '1'};
		constexpr std::array<std::uint8_t, 4> Rsds{'R', 'S', 'D', 'S'};
		constexpr std::size_t PayloadSize = 32;
		// SHA-256 of the Authenticode signer's public-key bit string, taken
		// from the signed HydraHook release. Certificate renewal with the same
		// key preserves compatibility.
		constexpr std::array<BYTE, 32> PublisherKey{
			0x1a, 0xb2, 0xb2, 0x62, 0xb3, 0xd9, 0xde, 0x29, 0xfa, 0x2f, 0xbc, 0xff, 0xf7, 0xe7, 0x6a, 0x0a,
			0x46, 0xee, 0x78, 0x7a, 0xfe, 0xb3, 0x0a, 0xd4, 0x19, 0x29, 0xeb, 0x89, 0xb1, 0xd7, 0x96, 0x2e
		};

		template<typename T>
		bool ReadAt(std::span<const std::uint8_t> file, std::size_t offset, T& value)
		{
			if (offset > file.size() || sizeof(value) > file.size() - offset)
				return false;
			std::memcpy(&value, file.data() + offset, sizeof(value));
			return true;
		}

		bool IsTrustedPublisher(HANDLE file, const std::filesystem::path& path)
		{
			WINTRUST_FILE_INFO subject{};
			subject.cbStruct = sizeof(subject);
			subject.pcwszFilePath = path.c_str();
			subject.hFile = file;

			WINTRUST_DATA trust{};
			trust.cbStruct = sizeof(trust);
			trust.dwUIChoice = WTD_UI_NONE;
			trust.fdwRevocationChecks = WTD_REVOKE_NONE;
			trust.dwProvFlags = WTD_CACHE_ONLY_URL_RETRIEVAL;
			trust.dwUnionChoice = WTD_CHOICE_FILE;
			trust.pFile = &subject;
			trust.dwStateAction = WTD_STATEACTION_VERIFY;
			GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
			const LONG status = WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &trust);

			bool publisherMatches = false;
			if (status == ERROR_SUCCESS)
			{
				auto* provider = WTHelperProvDataFromStateData(trust.hWVTStateData);
				auto* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
				auto* certificate = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
				if (certificate && certificate->pCert && certificate->pCert->pCertInfo)
				{
					const auto& key = certificate->pCert->pCertInfo->SubjectPublicKeyInfo.PublicKey;
					std::array<BYTE, PublisherKey.size()> digest{};
					DWORD size = static_cast<DWORD>(digest.size());
					publisherMatches = CryptHashCertificate2(L"SHA256", 0, nullptr, key.pbData, key.cbData,
						digest.data(), &size) && size == digest.size() && digest == PublisherKey;
				}
			}

			trust.dwStateAction = WTD_STATEACTION_CLOSE;
			WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &trust);
			return publisherMatches;
		}

		std::optional<CatalogEntry> ReadCatalog(const std::filesystem::path& path, bool requireSignature)
		{
			// Share read access only and verify and read through this handle.
			// The loaded catalog is never mapped as executable code.
			const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (file == INVALID_HANDLE_VALUE)
				return std::nullopt;
			std::unique_ptr<void, decltype(&CloseHandle)> handle(file, CloseHandle);
			FILE_ATTRIBUTE_TAG_INFO attributes{};
			LARGE_INTEGER size{};
			if (GetFileType(file) != FILE_TYPE_DISK ||
				!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
				(attributes.FileAttributes & (FILE_ATTRIBUTE_REPARSE_POINT | FILE_ATTRIBUTE_DIRECTORY)) ||
				!GetFileSizeEx(file, &size) ||
				size.QuadPart <= 0 || size.QuadPart > MaxCatalogBytes)
				return std::nullopt;
			if (requireSignature && !IsTrustedPublisher(file, path))
				return std::nullopt;
			if (!SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN))
				return std::nullopt;
			std::vector<std::uint8_t> data(static_cast<std::size_t>(size.QuadPart));
			DWORD read = 0;
			if (!ReadFile(file, data.data(), static_cast<DWORD>(data.size()), &read, nullptr) || read != data.size())
				return std::nullopt;
			return ParseCatalog(data);
		}
	}

	std::optional<CatalogEntry> ParseCatalog(std::span<const std::uint8_t> file)
	{
		IMAGE_DOS_HEADER dos{};
		IMAGE_NT_HEADERS64 nt{};
		if (file.size() > MaxCatalogBytes || !ReadAt(file, 0, dos) || dos.e_magic != IMAGE_DOS_SIGNATURE ||
			dos.e_lfanew < static_cast<LONG>(sizeof(dos)) || !ReadAt(file, dos.e_lfanew, nt) ||
			nt.Signature != IMAGE_NT_SIGNATURE || nt.FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
			nt.FileHeader.SizeOfOptionalHeader != sizeof(nt.OptionalHeader) ||
			nt.OptionalHeader.Magic != IMAGE_NT_OPTIONAL_HDR64_MAGIC ||
			nt.OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_SECURITY ||
			nt.OptionalHeader.AddressOfEntryPoint != 0 || !(nt.FileHeader.Characteristics & IMAGE_FILE_DLL))
			return std::nullopt;

		const std::size_t sections = static_cast<std::size_t>(dos.e_lfanew) + sizeof(nt);
		if (nt.FileHeader.NumberOfSections > 96 ||
			sections + nt.FileHeader.NumberOfSections * sizeof(IMAGE_SECTION_HEADER) > nt.OptionalHeader.SizeOfHeaders)
			return std::nullopt;
		const auto& certificate = nt.OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_SECURITY];
		std::optional<CatalogEntry> result;
		for (std::size_t i = 0; i < nt.FileHeader.NumberOfSections; ++i)
		{
			IMAGE_SECTION_HEADER section{};
			if (!ReadAt(file, sections + i * sizeof(section), section))
				return std::nullopt;
			if (std::memcmp(section.Name, SectionName.data(), SectionName.size()) != 0)
				continue;
			const std::size_t raw = section.PointerToRawData;
			if (result || raw < nt.OptionalHeader.SizeOfHeaders || raw > file.size() ||
				section.Misc.VirtualSize != PayloadSize || section.SizeOfRawData < PayloadSize ||
				section.SizeOfRawData > file.size() - raw ||
				(section.Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)) ||
				(certificate.VirtualAddress && raw + section.SizeOfRawData > certificate.VirtualAddress))
				return std::nullopt;
			const auto payload = file.subspan(raw, PayloadSize);
			if (!std::equal(Magic.begin(), Magic.end(), payload.begin()) ||
				!std::equal(Rsds.begin(), Rsds.end(), payload.begin() + Magic.size()))
				return std::nullopt;
			CatalogEntry entry{};
			std::memcpy(entry.CodeView.data(), payload.data() + Magic.size(), entry.CodeView.size());
			std::memcpy(&entry.GetterRva, payload.data() + Magic.size() + entry.CodeView.size(), sizeof(entry.GetterRva));
			if (!entry.GetterRva)
				return std::nullopt;
			result = entry;
		}
		return result;
	}

	std::optional<CatalogEntry> ReadCatalogCandidate(const std::filesystem::path& path)
	{
		return ReadCatalog(path, false);
	}

	std::optional<CatalogEntry> ReadSignedCatalog(const std::filesystem::path& path)
	{
		return ReadCatalog(path, true);
	}

	std::optional<CatalogEntry> ReadUserCatalog()
	{
		const DWORD size = GetEnvironmentVariableW(L"LOCALAPPDATA", nullptr, 0);
		if (!size || size > 32767)
			return std::nullopt;
		std::wstring path(size, L'\0');
		const auto length = GetEnvironmentVariableW(L"LOCALAPPDATA", path.data(), size);
		if (!length || length >= size)
			return std::nullopt;
		path.resize(length);
		const std::filesystem::path directory(path);
		const auto root = directory.root_path().native();
		if (root.size() != 3 || root[1] != L':' || root[2] != L'\\' || GetDriveTypeW(root.c_str()) != DRIVE_FIXED)
			return std::nullopt;

		// Pin the drive to its local volume and open each directory without
		// following reparse points. Keep the directory handles until the catalog
		// is read so a checked component cannot be renamed during traversal.
		wchar_t volume[64]{};
		if (!GetVolumeNameForVolumeMountPointW(root.c_str(), volume, ARRAYSIZE(volume)))
			return std::nullopt;
		std::filesystem::path local(volume);
		std::vector<std::unique_ptr<void, decltype(&CloseHandle)>> directories;
		for (const auto& component : directory.relative_path() / L"HydraHook")
		{
			const auto& name = component.native();
			if (name.empty() || name.back() == L'.' || name.back() == L' ' ||
				name.find_first_of(L":/\\") != std::wstring::npos)
				return std::nullopt;
			local /= component;
			const HANDLE handle = CreateFileW(local.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES, FILE_SHARE_READ, nullptr,
				OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr);
			if (handle == INVALID_HANDLE_VALUE)
				return std::nullopt;
			directories.emplace_back(handle, CloseHandle);
			FILE_ATTRIBUTE_TAG_INFO attributes{};
			if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
				!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
				(attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				return std::nullopt;
		}
		return ReadSignedCatalog(local / L"HydraHookDxgiCatalog.dll");
	}

	const std::uint8_t* FindGetter(const std::uint8_t* image, std::span<const CatalogEntry> entries) noexcept
	{
		if (!image)
			return nullptr;
		// The module is already mapped by Windows. Bound reads to that image.
		const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
		const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(image + dos->e_lfanew);
		if (nt->FileHeader.Machine != IMAGE_FILE_MACHINE_AMD64 ||
			nt->OptionalHeader.NumberOfRvaAndSizes <= IMAGE_DIRECTORY_ENTRY_DEBUG)
			return nullptr;
		const DWORD imageSize = nt->OptionalHeader.SizeOfImage;
		const auto& directory = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
		if (!directory.VirtualAddress || directory.VirtualAddress >= imageSize ||
			directory.Size > imageSize - directory.VirtualAddress)
			return nullptr;

		const auto* debug = reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(image + directory.VirtualAddress);
		for (std::size_t i = 0; i < directory.Size / sizeof(*debug); ++i)
		{
			const auto& item = debug[i];
			if (item.Type != IMAGE_DEBUG_TYPE_CODEVIEW || !item.AddressOfRawData || item.AddressOfRawData >= imageSize)
				continue;
			for (const auto& entry : entries)
			{
				if (entry.GetterRva < imageSize && item.SizeOfData >= entry.CodeView.size() &&
					entry.CodeView.size() <= imageSize - item.AddressOfRawData &&
					std::memcmp(image + item.AddressOfRawData, entry.CodeView.data(), entry.CodeView.size()) == 0)
					return image + entry.GetterRva;
			}
		}
		return nullptr;
	}

	ID3D12CommandQueue* QueryPresentQueue(IDXGISwapChain* chain, const std::uint8_t* expectedMethod)
	{
		if (!chain || !expectedMethod)
			return nullptr;
		// IDXGISwapChainInternal slots 0-2 are IUnknown. AcquireBuffer and
		// GetResourceParent precede GetCurrentCommandQueue at slot 5.
		constexpr IID iid = {0xd75fab3e, 0x73b6, 0x4fdf, {0xa4, 0x7e, 0xf3, 0x5c, 0xa1, 0x8a, 0x7d, 0xbf}};
		Microsoft::WRL::ComPtr<IUnknown> internal;
		if (FAILED(chain->QueryInterface(iid, reinterpret_cast<void**>(internal.GetAddressOf()))) || !internal)
			return nullptr;
		const auto* const* vtable = *reinterpret_cast<const void* const* const*>(internal.Get());
		const void* method = vtable[5];
		if (method != expectedMethod)
			return nullptr;

		using Getter = HRESULT (STDMETHODCALLTYPE*)(IUnknown*, REFIID, void**);
		Microsoft::WRL::ComPtr<ID3D12CommandQueue> queue;
		if (FAILED(reinterpret_cast<Getter>(method)(internal.Get(), IID_PPV_ARGS(&queue))) ||
			!queue || queue->GetDesc().Type != D3D12_COMMAND_LIST_TYPE_DIRECT)
			return nullptr;
		return queue.Detach();
	}
}
