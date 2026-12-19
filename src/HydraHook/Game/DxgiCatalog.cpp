#include "DxgiCatalog.h"

#include <Windows.h>
#include <d3d12.h>
#include <dxgi.h>
#include <wrl/client.h>
#include <algorithm>
#include <cstring>

namespace hydrahook::dxgi
{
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
