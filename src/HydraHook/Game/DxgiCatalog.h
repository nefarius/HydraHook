#pragma once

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

	// Caller serializes these operations. One worker consumes the latest
	// request. A rehook replaces the request, even while a read is in flight.
	class CatalogReadQueue
	{
	public:
		std::optional<std::uint64_t> Request(bool enabled) noexcept
		{
			++generation_;
			pending_ = enabled;
			entry_.reset();
			if (enabled && !active_)
				return generation_;
			return std::nullopt;
		}

		std::optional<std::uint64_t> Claim() noexcept
		{
			if (!pending_ || active_)
				return std::nullopt;
			active_ = true;
			return generation_;
		}

		std::optional<std::uint64_t> Finish(std::uint64_t generation, std::optional<CatalogEntry> entry) noexcept
		{
			if (pending_ && generation != generation_)
				return generation_;
			if (pending_)
				entry_ = entry;
			pending_ = false;
			active_ = false;
			return std::nullopt;
		}

		void StartFailed(std::uint64_t generation) noexcept
		{
			if (generation_ == generation && !active_)
				pending_ = false;
		}

		bool Pending() const noexcept { return pending_; }
		const std::optional<CatalogEntry>& Entry() const noexcept { return entry_; }

	private:
		std::optional<CatalogEntry> entry_;
		std::uint64_t generation_ = 0;
		bool pending_ = false;
		bool active_ = false;
	};

	// The unsigned parser is also used by the isolated publishing test. Only
	// ReadSignedCatalog supplies entries to the running engine.
	std::optional<CatalogEntry> ParseCatalog(std::span<const std::uint8_t> file);
	std::optional<CatalogEntry> ReadCatalogCandidate(const std::filesystem::path& path);
	std::optional<CatalogEntry> ReadSignedCatalog(const std::filesystem::path& path);
	std::optional<CatalogEntry> ReadUserCatalog();

	const std::uint8_t* FindGetter(const std::uint8_t* image, std::span<const CatalogEntry> entries) noexcept;
	ID3D12CommandQueue* QueryPresentQueue(IDXGISwapChain* chain, const std::uint8_t* expectedMethod);
}
