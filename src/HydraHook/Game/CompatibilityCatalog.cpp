#include "DxgiCatalog.h"

#include <Windows.h>
#include "AudioSesCatalog.h"
#include <softpub.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <type_traits>

#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#pragma comment(lib, "Wintrust.lib")
#pragma comment(lib, "Crypt32.lib")

namespace hydrahook::catalog
{
	namespace
	{
		constexpr DWORD MaxCatalogBytes = 1024 * 1024;
		constexpr std::array<char, 8> SectionName{'.', 'h', 'h', 'c', 'a', 't', 0, 0};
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

		template<class Parser>
		auto ReadCatalog(const std::filesystem::path& path, bool requireSignature, Parser parse) -> decltype(parse({}))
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
			return parse(data);
		}
	}

	std::optional<std::span<const std::uint8_t>> Payload(std::span<const std::uint8_t> file, std::size_t payloadSize)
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
		std::optional<std::span<const std::uint8_t>> result;
		for (std::size_t i = 0; i < nt.FileHeader.NumberOfSections; ++i)
		{
			IMAGE_SECTION_HEADER section{};
			if (!ReadAt(file, sections + i * sizeof(section), section))
				return std::nullopt;
			if (std::memcmp(section.Name, SectionName.data(), SectionName.size()) != 0)
				continue;
			const std::size_t raw = section.PointerToRawData;
			if (result || raw < nt.OptionalHeader.SizeOfHeaders || raw > file.size() ||
				section.Misc.VirtualSize != payloadSize || section.SizeOfRawData < payloadSize ||
				section.SizeOfRawData > file.size() - raw ||
				(section.Characteristics & (IMAGE_SCN_MEM_WRITE | IMAGE_SCN_MEM_EXECUTE)) ||
				(certificate.VirtualAddress && raw + section.SizeOfRawData > certificate.VirtualAddress))
				return std::nullopt;
			result = file.subspan(raw, payloadSize);
		}
		return result;
	}

	template<class Parser>
	auto ReadUser(const wchar_t* filename, Parser parse) -> decltype(parse({}))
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
			decltype(directories)::value_type owner(handle, CloseHandle);
			directories.push_back(std::move(owner));
			FILE_ATTRIBUTE_TAG_INFO attributes{};
			if (!GetFileInformationByHandleEx(handle, FileAttributeTagInfo, &attributes, sizeof(attributes)) ||
				!(attributes.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) ||
				(attributes.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
				return std::nullopt;
		}
		return ReadCatalog(local / filename, true, parse);
	}

}

namespace hydrahook::dxgi
{
	std::optional<CatalogEntry> ParseCatalog(std::span<const std::uint8_t> file)
	{
		constexpr std::array<std::uint8_t, 4> Magic{'H', 'H', 'Q', '1'};
		constexpr std::array<std::uint8_t, 4> Rsds{'R', 'S', 'D', 'S'};
		constexpr std::size_t PayloadSize = 32;
		const auto section = catalog::Payload(file, PayloadSize);
		if (!section)
			return std::nullopt;
		const auto payload = *section;
		if (!std::equal(Magic.begin(), Magic.end(), payload.begin()) ||
			!std::equal(Rsds.begin(), Rsds.end(), payload.begin() + Magic.size()))
			return std::nullopt;
		CatalogEntry entry{};
		std::memcpy(entry.CodeView.data(), payload.data() + Magic.size(), entry.CodeView.size());
		std::memcpy(&entry.GetterRva, payload.data() + Magic.size() + entry.CodeView.size(), sizeof(entry.GetterRva));
		if (!entry.GetterRva)
			return std::nullopt;
		return entry;
	}

	std::optional<CatalogEntry> ReadCatalogCandidate(const std::filesystem::path& path)
	{
		return catalog::ReadCatalog(path, false, ParseCatalog);
	}

	std::optional<CatalogEntry> ReadSignedCatalog(const std::filesystem::path& path)
	{
		return catalog::ReadCatalog(path, true, ParseCatalog);
	}

	std::optional<CatalogEntry> ReadUserCatalog()
	{
		return catalog::ReadUser(L"HydraHookDxgiCatalog.dll", ParseCatalog);
	}
}

namespace CoreAudioHooking
{
	std::optional<AudioSesBuild> ParseAudioCatalog(std::span<const std::uint8_t> file)
	{
		// HHA1 is a fixed little-endian record of 32-bit fields and the raw RSDS prefix.
		static_assert(sizeof(AudioSesBuild) == 68 && std::is_trivially_copyable_v<AudioSesBuild>);
		const auto payload = hydrahook::catalog::Payload(file, 4 + sizeof(AudioSesBuild));
		if (!payload || std::memcmp(payload->data(), "HHA1", 4))
			return std::nullopt;
		AudioSesBuild b{};
		std::memcpy(&b, payload->data() + 4, sizeof(b));
		const unsigned char zero[16]{};
		if (std::memcmp(b.codeView, "RSDS", 4) || !std::memcmp(b.codeView + 4, zero, 16) ||
			!std::memcmp(b.codeView + 20, zero, 4) || b.imageSize < 40 || !b.codeViewRva ||
			b.codeViewRva > b.imageSize - 24)
			return std::nullopt;
		std::array addresses{b.getBuffer, b.releaseBuffer, b.renderTable, b.inspectableTable, b.clientTable};
		std::sort(addresses.begin(), addresses.end());
		if (!addresses.front() || addresses.back() >= b.imageSize ||
			std::adjacent_find(addresses.begin(), addresses.end()) != addresses.end())
			return std::nullopt;
		for (auto table : {b.renderTable, b.inspectableTable, b.clientTable})
			if (table % 8 || table > b.imageSize - (table == b.renderTable ? 40 : 8))
				return std::nullopt;
		const auto& l = b.layout;
		for (auto offset : {l.parent, l.format, l.shareMode, l.activity})
			if (!offset || offset > 0x10000 || offset % 4)
				return std::nullopt;
		if (l.parent % 8 || l.format % 8 || l.parent == l.format || l.shareMode < 16 || l.activity < 16 ||
			(l.shareMode < l.activity + 16 && l.activity < l.shareMode + 4))
			return std::nullopt;
		return b;
	}

	std::optional<AudioSesBuild> ReadAudioCandidate(const std::filesystem::path& path)
	{
		return hydrahook::catalog::ReadCatalog(path, false, ParseAudioCatalog);
	}

	std::optional<AudioSesBuild> ReadSignedAudioCatalog(const std::filesystem::path& path)
	{
		return hydrahook::catalog::ReadCatalog(path, true, ParseAudioCatalog);
	}

	std::optional<AudioSesBuild> ReadUserAudioCatalog()
	{
		return hydrahook::catalog::ReadUser(L"HydraHookAudioSesCatalog.dll", ParseAudioCatalog);
	}
}
