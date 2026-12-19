#pragma once
#include "CompatibilityCatalog.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <optional>
#include <span>

struct IDXGISwapChain;
struct ID3D12CommandQueue;

namespace hydrahook::dxgi
{
	struct CatalogEntry
	{
		std::array<std::uint8_t, 24> CodeView;
		std::uint32_t GetterRva;
	};

	using CatalogReadQueue = catalog::ReadQueue<CatalogEntry>;

	// The unsigned parser is also used by the isolated publishing test. Only
	// ReadSignedCatalog supplies entries to the running engine.
	std::optional<CatalogEntry> ParseCatalog(std::span<const std::uint8_t> file);
	std::optional<CatalogEntry> ReadCatalogCandidate(const std::filesystem::path& path);
	std::optional<CatalogEntry> ReadSignedCatalog(const std::filesystem::path& path);
	std::optional<CatalogEntry> ReadUserCatalog();

	const std::uint8_t* FindGetter(const std::uint8_t* image, std::span<const CatalogEntry> entries) noexcept;
	ID3D12CommandQueue* QueryPresentQueue(IDXGISwapChain* chain, const std::uint8_t* expectedMethod);
}
